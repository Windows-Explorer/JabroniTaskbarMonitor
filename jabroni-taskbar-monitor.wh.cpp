// ==WindhawkMod==
// @id              jabroni-taskbar-monitor
// @name            Jabroni Taskbar Monitor
// @description     Shows CPU and RAM usage in a selectable position on the Windows 11 taskbar.
// @version         0.4.0
// @license         GPL-3.0
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lole32 -loleaut32 -lruntimeobject -lcomctl32
// ==/WindhawkMod==

// ==WindhawkModSettings==
/*
- position: beforeTray
  $name: Position
  $name:ru-RU: Расположение
  $description: The monitor hides if there is not enough room at the selected position.
  $description:ru-RU: Если в выбранном месте не хватает места, индикатор скрывается.
  $options:
  - leftEdge: At the left edge
  - beforeApps: Left of app buttons
  - afterApps: Right of app buttons
  - center: At the center of the taskbar
  - betweenAppsAndTray: Between app buttons and tray
  - beforeTray: Left of the tray
  - afterTray: Right of the tray
  - rightEdge: At the right edge
  $options:ru-RU:
  - leftEdge: У левого края
  - beforeApps: Слева от кнопок приложений
  - afterApps: Справа от кнопок приложений
  - center: По центру панели
  - betweenAppsAndTray: Посередине между приложениями и треем
  - beforeTray: Слева от трея
  - afterTray: Справа от трея
  - rightEdge: У правого края
- leftGap: 6
  $name: Left gap
  $name:ru-RU: Отступ слева
  $description: Space to the left of the block in logical pixels.
  $description:ru-RU: Расстояние слева от блока в логических пикселях.
- rightGap: 6
  $name: Right gap
  $name:ru-RU: Отступ справа
  $description: Space to the right of the block in logical pixels.
  $description:ru-RU: Расстояние справа от блока в логических пикселях.
- metricsGap: 4
  $name: CPU and RAM gap
  $name:ru-RU: Отступ между CPU и RAM
  $description: Space between the two readings in logical pixels.
  $description:ru-RU: Расстояние между показателями в логических пикселях.
*/
// ==/WindhawkModSettings==

#include <windhawk_utils.h>
#include <unknwn.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

#undef GetCurrentTime
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Media.h>

namespace {

using winrt::Windows::Foundation::Rect;
using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::UI::Xaml::Controls;
using Media::TranslateTransform;
using Media::VisualTreeHelper;

using GetTaskbarHost = void(WINAPI*)(void*, void**);
using ReleaseHost = void(WINAPI*)(void*);

enum class Position {
    LeftEdge, BeforeApps, AfterApps, Center, BetweenAppsAndTray,
    BeforeTray, AfterTray, RightEdge,
};

struct Settings {
    Position position = Position::BeforeTray;
    float leftGap = 6;
    float rightGap = 6;
    float metricsGap = 4;
};

struct TaskbarButtons {
    std::vector<Rect> occupied;
    float appsLeft = std::numeric_limits<float>::infinity();
    float appsRight = -std::numeric_limits<float>::infinity();
};

std::mutex g_settingsMutex;
Settings g_settings;
void* g_taskBandSiteVtable = nullptr;
GetTaskbarHost g_getHost = nullptr;
BYTE* g_frameHeightCode = nullptr;
ReleaseHost g_releaseHost = nullptr;
HMODULE g_taskbarModule = nullptr;
HWND g_taskbar = nullptr;
UINT g_controlMessage = 0;
[[clang::no_destroy]] std::jthread g_attachThread;
uint64_t g_previousIdle = 0;
uint64_t g_previousTotal = 0;
[[clang::no_destroy]] Canvas g_layer{nullptr};
[[clang::no_destroy]] StackPanel g_label{nullptr};
[[clang::no_destroy]] TextBlock g_cpuLabel{nullptr};
[[clang::no_destroy]] TextBlock g_ramLabel{nullptr};
[[clang::no_destroy]] FrameworkElement g_shiftedTray{nullptr};
[[clang::no_destroy]] TranslateTransform g_trayShift{nullptr};

Position ReadPosition(std::wstring_view value) {
    if (value == L"leftEdge") return Position::LeftEdge;
    if (value == L"beforeApps") return Position::BeforeApps;
    if (value == L"afterApps") return Position::AfterApps;
    if (value == L"center") return Position::Center;
    if (value == L"betweenAppsAndTray") return Position::BetweenAppsAndTray;
    if (value == L"afterTray") return Position::AfterTray;
    if (value == L"rightEdge") return Position::RightEdge;
    return Position::BeforeTray;
}

void LoadSettings() {
    auto value = WindhawkUtils::StringSetting::make(L"position");
    auto readGap = [](PCWSTR name) {
        return static_cast<float>(std::max(0, Wh_GetIntSetting(name)));
    };
    Settings settings{
        ReadPosition(value.get()),
        readGap(L"leftGap"),
        readGap(L"rightGap"),
        readGap(L"metricsGap"),
    };
    std::lock_guard lock(g_settingsMutex);
    g_settings = settings;
}

Settings CurrentSettings() {
    std::lock_guard lock(g_settingsMutex);
    return g_settings;
}

UINT_PTR SampleTimerId() {
    return reinterpret_cast<UINT_PTR>(&g_previousTotal);
}

XamlRoot FindTaskbarRoot(HWND taskbar) {
    auto bandWindow = static_cast<HWND>(GetPropW(taskbar, L"TaskbandHWND"));
    if (!bandWindow) {
        return nullptr;
    }

    auto site = reinterpret_cast<void**>(GetWindowLongPtrW(bandWindow, 0));
    if (!site) {
        return nullptr;
    }
    for (int slot = 0; slot < 21; ++slot) {
        if (site[slot] != g_taskBandSiteVtable) {
            continue;
        }

        void* host[2]{};
        g_getHost(site + slot, host);
        FrameworkElement element{nullptr};
        if (host[0] && host[1]) {
            auto field = static_cast<BYTE*>(host[0]) + g_frameHeightCode[7];
            if (auto unknown = *reinterpret_cast<::IUnknown**>(field)) {
                unknown->QueryInterface(winrt::guid_of<FrameworkElement>(),
                                        winrt::put_abi(element));
            }
        }
        if (host[1]) {
            g_releaseHost(host[1]);
        }
        return element ? element.XamlRoot() : nullptr;
    }
    return nullptr;
}

void FindTaskbarParts(FrameworkElement element, Grid& panel,
                      FrameworkElement& tray) {
    if (!element || (panel && tray)) {
        return;
    }
    auto type = winrt::get_class_name(element);
    if (type == L"Taskbar.TaskbarFrame") {
        for (int index = 0; index < VisualTreeHelper::GetChildrenCount(element);
             ++index) {
            auto grid = VisualTreeHelper::GetChild(element, index).try_as<Grid>();
            if (grid && grid.Name() == L"RootGrid") {
                panel = grid;
                break;
            }
        }
    } else if (type == L"SystemTray.SystemTrayFrame" ||
               element.Name() == L"SystemTrayFrame") {
        tray = element;
        return;
    }
    for (int index = 0; index < VisualTreeHelper::GetChildrenCount(element);
         ++index) {
        FindTaskbarParts(
            VisualTreeHelper::GetChild(element, index).try_as<FrameworkElement>(),
            panel, tray);
    }
}

Rect BoundsIn(FrameworkElement element, Canvas layer) {
    return element.TransformToVisual(layer).TransformBounds(
        {0, 0, static_cast<float>(element.ActualWidth()),
         static_cast<float>(element.ActualHeight())});
}

void MeasureTaskbarButtons(FrameworkElement element, FrameworkElement tray,
                           Canvas layer, TaskbarButtons& buttons) {
    if (!element || element == tray || element == layer ||
        element.Visibility() != Visibility::Visible || element.Opacity() == 0) {
        return;
    }
    auto type = winrt::get_class_name(element);
    bool app = type == L"Taskbar.TaskListButton" ||
               type == L"Taskbar.OverflowToggleButton";
    if (app || element.try_as<Primitives::ButtonBase>() ||
        type == L"Taskbar.StartButton" ||
        type == L"Taskbar.TaskViewButton" || type == L"Taskbar.SearchBoxButton" ||
        type == L"Taskbar.SearchBoxLaunchListButton" ||
        type == L"Taskbar.ExperienceToggleButton" ||
        type == L"Taskbar.AugmentedEntryPointButton" ||
        type == L"SystemTray.CopilotIcon" || element.Name() == L"ShowDesktopStack") {
        auto bounds = BoundsIn(element, layer);
        if (bounds.Width > 0 && bounds.Height > 0) {
            buttons.occupied.push_back(bounds);
            if (app) {
                buttons.appsLeft = std::min(buttons.appsLeft, bounds.X);
                buttons.appsRight = std::max(buttons.appsRight, bounds.X + bounds.Width);
            }
        }
        return;
    }
    for (int index = 0; index < VisualTreeHelper::GetChildrenCount(element);
         ++index) {
        MeasureTaskbarButtons(
            VisualTreeHelper::GetChild(element, index).try_as<FrameworkElement>(),
            tray, layer, buttons);
    }
}

bool Overlaps(Rect first, Rect second) {
    constexpr float tolerance = 0.1f;
    return first.X < second.X + second.Width - tolerance &&
           first.X + first.Width > second.X + tolerance &&
           first.Y < second.Y + second.Height - tolerance &&
           first.Y + first.Height > second.Y + tolerance;
}

bool OverlapsButton(Rect slot, const TaskbarButtons& buttons) {
    return std::ranges::any_of(buttons.occupied, [slot](Rect button) {
        return Overlaps(slot, button);
    });
}

Rect WithHorizontalGap(Rect slot, float left, float right) {
    return {slot.X - left, slot.Y, slot.Width + left + right, slot.Height};
}

void RestoreTray() {
    if (g_shiftedTray && g_shiftedTray.RenderTransform() == g_trayShift) {
        g_shiftedTray.ClearValue(UIElement::RenderTransformProperty());
    }
    g_trayShift = nullptr;
    g_shiftedTray = nullptr;
}

bool CanShiftTray(FrameworkElement tray) {
    if (tray.ReadLocalValue(UIElement::RenderTransformProperty()) !=
        DependencyProperty::UnsetValue()) {
        return false;
    }
    using winrt::Windows::Foundation::Point;
    auto transform = tray.RenderTransform();
    return !transform ||
           (transform.TransformPoint({0, 0}) == Point{0, 0} &&
            transform.TransformPoint({1, 0}) == Point{1, 0} &&
            transform.TransformPoint({0, 1}) == Point{0, 1});
}

Rect MakeRoomAfterTray(FrameworkElement tray, Rect bounds, Rect rightmostSlot,
                       const TaskbarButtons& buttons, const Settings& settings) {
    if (g_trayShift) {
        bounds.X -= static_cast<float>(g_trayShift.X());
    }
    float shift = rightmostSlot.X - settings.leftGap - (bounds.X + bounds.Width);
    Rect shifted = bounds;
    shifted.X += shift;
    constexpr float trayClearance = 6;
    if (shift >= 0 || shifted.X < trayClearance ||
        OverlapsButton(WithHorizontalGap(shifted, trayClearance, trayClearance), buttons) ||
        OverlapsButton(WithHorizontalGap(rightmostSlot, settings.leftGap,
                                        settings.rightGap), buttons) ||
        (!g_trayShift && !CanShiftTray(tray))) {
        RestoreTray();
        return bounds;
    }

    if (g_trayShift) {
        if (std::abs(g_trayShift.X() - shift) > 0.01) {
            g_trayShift.X(shift);
        }
    } else {
        TranslateTransform translation;
        translation.X(shift);
        tray.RenderTransform(translation);
        g_shiftedTray = tray;
        g_trayShift = translation;
    }
    return shifted;
}

float PositionLeft(const Settings& settings, float width, float rightmostLeft,
                   Rect tray, const TaskbarButtons& buttons) {
    switch (settings.position) {
        case Position::LeftEdge:
            return settings.leftGap;
        case Position::BeforeApps:
            return buttons.appsLeft - settings.rightGap - width;
        case Position::AfterApps:
            return buttons.appsRight + settings.leftGap;
        case Position::Center:
            return (rightmostLeft + settings.leftGap) / 2;
        case Position::BetweenAppsAndTray:
            return (buttons.appsRight + settings.leftGap +
                    tray.X - settings.rightGap - width) / 2;
        case Position::BeforeTray:
            return tray.X - settings.rightGap - width;
        case Position::AfterTray:
            return tray.X + tray.Width + settings.leftGap;
        case Position::RightEdge:
            return rightmostLeft;
    }
    return tray.X - settings.rightGap - width;
}

void RemoveLabel() {
    RestoreTray();
    if (g_layer) {
        if (auto panel = VisualTreeHelper::GetParent(g_layer).try_as<Grid>()) {
            auto children = panel.Children();
            uint32_t index;
            if (children.IndexOf(g_layer, index)) {
                children.RemoveAt(index);
            }
        }
        g_cpuLabel = nullptr;
        g_ramLabel = nullptr;
        g_label = nullptr;
        g_layer = nullptr;
    }
}

void Render(HWND taskbar, const wchar_t* cpuText, const wchar_t* ramText) {
    auto xaml = FindTaskbarRoot(taskbar);
    auto content = xaml ? xaml.Content().try_as<FrameworkElement>() : nullptr;
    Grid panel{nullptr};
    FrameworkElement tray{nullptr};
    FindTaskbarParts(content, panel, tray);
    if (!panel || !tray || tray.Visibility() != Visibility::Visible) {
        RemoveLabel();
        return;
    }

    if (!g_layer || VisualTreeHelper::GetParent(g_layer) != panel) {
        RemoveLabel();
        Canvas layer;
        layer.IsHitTestVisible(false);
        Canvas::SetZIndex(layer, 1);
        Grid::SetColumnSpan(layer, std::max(1u, panel.ColumnDefinitions().Size()));
        Grid::SetRowSpan(layer, std::max(1u, panel.RowDefinitions().Size()));
        StackPanel label;
        label.Orientation(Orientation::Horizontal);
        label.Opacity(0);
        TextBlock cpuLabel;
        TextBlock ramLabel;
        cpuLabel.FontSize(12);
        ramLabel.FontSize(12);
        label.Children().Append(cpuLabel);
        label.Children().Append(ramLabel);
        layer.Children().Append(label);
        panel.Children().Append(layer);
        g_layer = layer;
        g_label = label;
        g_cpuLabel = cpuLabel;
        g_ramLabel = ramLabel;
    }

    auto settings = CurrentSettings();
    if (g_cpuLabel.Text() != cpuText) {
        g_cpuLabel.Text(cpuText);
    }
    if (g_ramLabel.Text() != ramText) {
        g_ramLabel.Text(ramText);
    }
    if (g_label.Spacing() != settings.metricsGap) {
        g_label.Spacing(settings.metricsGap);
    }
    constexpr float unbounded = std::numeric_limits<float>::infinity();
    g_label.Measure({unbounded, unbounded});
    auto size = g_label.DesiredSize();
    auto position = settings.position;
    bool canMoveTray = position == Position::AfterTray || position == Position::RightEdge;
    if (g_shiftedTray && (!canMoveTray || g_shiftedTray != tray ||
                         tray.RenderTransform() != g_trayShift)) {
        RestoreTray();
    }
    auto trayBounds = BoundsIn(tray, g_layer);
    float rightmostLeft =
        static_cast<float>(g_layer.ActualWidth()) - size.Width - settings.rightGap;
    float freeHeight = static_cast<float>(g_layer.ActualHeight()) - size.Height;
    if (trayBounds.Width <= 0 || trayBounds.Height <= 0 ||
        rightmostLeft < settings.leftGap || freeHeight < 0) {
        RestoreTray();
        g_label.Opacity(0);
        return;
    }

    TaskbarButtons buttons;
    MeasureTaskbarButtons(content, tray, g_layer, buttons);
    Rect slot{rightmostLeft, freeHeight / 2, size.Width, size.Height};
    if (canMoveTray) {
        trayBounds = MakeRoomAfterTray(tray, trayBounds, slot, buttons, settings);
    }
    slot.X = PositionLeft(settings, size.Width, rightmostLeft, trayBounds, buttons);
    auto padded = WithHorizontalGap(slot, settings.leftGap, settings.rightGap);
    bool fits = slot.X >= settings.leftGap - 0.1f && slot.X <= rightmostLeft + 0.1f &&
                !Overlaps(padded, trayBounds) && !OverlapsButton(padded, buttons);
    if (fits) {
        Canvas::SetLeft(g_label, slot.X);
        Canvas::SetTop(g_label, slot.Y);
    } else {
        RestoreTray();
    }
    g_label.Opacity(fits ? 1 : 0);
}

uint64_t TickCount(FILETIME time) {
    return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

bool SampleCpu(long& cpu) {
    FILETIME idleTime{}, kernelTime{}, userTime{};
    if (!GetSystemTimes(&idleTime, &kernelTime, &userTime)) {
        g_previousTotal = 0;
        return false;
    }

    uint64_t idle = TickCount(idleTime);
    uint64_t total = TickCount(kernelTime) + TickCount(userTime);
    bool hasInterval = g_previousTotal && total > g_previousTotal &&
                       idle >= g_previousIdle;
    uint64_t elapsed = total - g_previousTotal;
    uint64_t idleElapsed = idle - g_previousIdle;
    g_previousTotal = total;
    g_previousIdle = idle;
    if (!hasInterval || idleElapsed > elapsed) {
        return false;
    }
    cpu = std::lround(100.0 * (elapsed - idleElapsed) / elapsed);
    return true;
}

void Update(HWND taskbar) {
    long cpu;
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (!SampleCpu(cpu) || !GlobalMemoryStatusEx(&memory)) {
        RestoreTray();
        if (g_label) {
            g_label.Opacity(0);
        }
        return;
    }
    wchar_t cpuText[16], ramText[16];
    std::swprintf(cpuText, 16, L"CPU: %ld%%", cpu);
    std::swprintf(ramText, 16, L"RAM: %lu%%", memory.dwMemoryLoad);
    Render(taskbar, cpuText, ramText);
}

LRESULT CALLBACK TaskbarSubclass(HWND window, UINT message, WPARAM wParam,
                                 LPARAM lParam, DWORD_PTR) {
    try {
        if (message == g_controlMessage && wParam) {
            SetTimer(window, SampleTimerId(), 1000, nullptr);
            Update(window);
            return 0;
        }
        if (message == g_controlMessage || message == WM_NCDESTROY) {
            KillTimer(window, SampleTimerId());
            g_previousTotal = 0;
            RemoveLabel();
        } else if (message == WM_TIMER && wParam == SampleTimerId()) {
            Update(window);
            return 0;
        }
    } catch (...) {
        Wh_Log(L"Taskbar update failed");
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

}

BOOL Wh_ModInit() {
    HWND existingTaskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    DWORD processId = 0;
    if (GetWindowThreadProcessId(existingTaskbar, &processId) &&
        processId != GetCurrentProcessId()) {
        return FALSE;
    }

    g_controlMessage = RegisterWindowMessageW(L"JabroniTaskbarMonitor.Control");
    if (!g_controlMessage) {
        return FALSE;
    }
    HMODULE taskbar = LoadLibraryExW(L"taskbar.dll", nullptr,
                                    LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!taskbar) {
        return FALSE;
    }
    WindhawkUtils::SYMBOL_HOOK symbols[] = {
        {{LR"(const CTaskBand::`vftable'{for `ITaskListWndSite'})"},
         &g_taskBandSiteVtable},
        {{L"public: virtual class std::shared_ptr<class TaskbarHost> __cdecl "
          L"CTaskBand::GetTaskbarHost(void)const "}, &g_getHost},
        {{L"public: int __cdecl TaskbarHost::FrameHeight(void)const "},
         &g_frameHeightCode},
        {{L"public: void __cdecl std::_Ref_count_base::_Decref(void)"},
         &g_releaseHost},
    };
    if (!WindhawkUtils::HookSymbols(taskbar, symbols, ARRAYSIZE(symbols))) {
        FreeLibrary(taskbar);
        return FALSE;
    }
    auto code = g_frameHeightCode;
    if (!code || code[0] != 0x48 || code[1] != 0x83 || code[2] != 0xEC ||
        code[4] != 0x48 || code[5] != 0x83 || code[6] != 0xC1 ||
        code[7] > 0x7F) {
        FreeLibrary(taskbar);
        return FALSE;
    }
    g_taskbarModule = taskbar;
    LoadSettings();
    return TRUE;
}

void Wh_ModAfterInit() {
    g_attachThread = std::jthread([](std::stop_token stop) {
        while (!stop.stop_requested()) {
            HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (taskbar) {
                DWORD processId = 0;
                GetWindowThreadProcessId(taskbar, &processId);
                if (processId != GetCurrentProcessId()) {
                    return;
                }
                if (WindhawkUtils::SetWindowSubclassFromAnyThread(
                        taskbar, TaskbarSubclass, 0)) {
                    g_taskbar = taskbar;
                    SendMessageW(taskbar, g_controlMessage, TRUE, 0);
                    return;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    });
}

void Wh_ModSettingsChanged() {
    LoadSettings();
}

void Wh_ModBeforeUninit() {
    if (g_attachThread.joinable()) {
        g_attachThread.request_stop();
        g_attachThread.join();
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(g_taskbar, &processId);
    if (processId == GetCurrentProcessId()) {
        SendMessageW(g_taskbar, g_controlMessage, FALSE, 0);
        WindhawkUtils::RemoveWindowSubclassFromAnyThread(g_taskbar, TaskbarSubclass);
    }
    g_taskbar = nullptr;
    FreeLibrary(g_taskbarModule);
    g_taskbarModule = nullptr;
}
