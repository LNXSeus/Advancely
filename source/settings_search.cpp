// Copyright (c) 2026 LNXSeus. All Rights Reserved.
//
// This project is proprietary software. You are granted a license to use the software as-is.
// You may not copy, distribute, modify, reverse-engineer, maintain a fork, or use this software
// or its source code in any way without the express written permission of the copyright holder.
//
// Created by Linus on 07.10.2026.
//

#include "settings_search.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "imgui/imgui_internal.h"

// How the index is built: while the settings window is closed (at startup and after every close) it
// is laid out hidden for a few frames, showing every tab for one frame. During those frames:
//  - ImGui's test-engine hooks report the label of every labeled widget (IMGUI_ENABLE_TEST_ENGINE is
//    set in CMakeLists.txt; the hooks only run while TestEngineHookItems is on),
//  - ImGui's text logging records what each tab draws, which names the widgets the hooks don't
//    (combos, color pickers, plain text) and holds the text of the rich tooltips,
//  - every settings_tooltip_wanted() returns true, so each tooltip is built and recorded instead
//    of shown.

#define SEARCH_MAX_INDEX_FRAMES 60
#define SEARCH_MAX_RESULTS 100
#define SEARCH_BAR_WIDTH 300.0f
#define SEARCH_DROPDOWN_MIN_WIDTH 480.0f
#define SEARCH_DROPDOWN_MAX_HEIGHT 420.0f
#define SEARCH_TOOLTIP_WRAP_EMS 45.0f
#define SEARCH_JUMP_MAX_FRAMES 10
#define SEARCH_JUMP_SCROLL_FRAMES 2 // a tab shown for the first time has no content height yet, so the scroll is repeated once
#define SEARCH_FLASH_SECONDS 1.5f
#define SETTINGS_WINDOW_MAX_HEIGHT 880.0f
#define SETTINGS_TAB_MIN_HEIGHT 120.0f

struct SearchEntry {
    std::string tab;
    std::string label;
    std::string tooltip;
    std::string keywords; // extra searchable lines, like a hotkey's bound key
    ImGuiID id;
    ImVec2 rel_min; // rect to highlight, relative to the tab's scroll region content
    ImVec2 rel_max;
    ImVec2 anchor; // where the widget with `id` started; the rect moves along with it
    ImGuiID section = 0; // the collapsing header it sits under, opened when jumping to it
    TrackerControl tracker_control = TRACKER_CONTROL_NONE; // set for a control outside the settings window
};

struct ItemRef {
    ImGuiID id;
    std::string label;
    ImVec2 rel_min;
    ImVec2 rel_max;
};

struct TabRef {
    std::string label;
    ImGuiID id;
};

enum IndexPhase {
    INDEX_IDLE,
    INDEX_WAIT, // the opening frame: lets a tab selection requested on open settle first
    INDEX_RUN, // one tab per frame
    INDEX_RESTORE, // back to the tab that was open
};

static IndexPhase s_phase = INDEX_IDLE;
static bool s_index_stale = true;
static int s_index_frames = 0;
static bool s_retry_allowed = false;
static bool s_retry_pending = false;
static std::vector<SearchEntry> s_building;
static std::vector<SearchEntry> s_index;
static std::vector<SearchEntry> s_tracker_controls;
static std::vector<std::string> s_indexed_tabs;
static std::string s_original_tab;

static std::vector<TabRef> s_tabs;
static ImGuiID s_tab_bar_id = 0;
static std::string s_open_tab; // the tab whose contents were drawn this frame
static std::string s_select_tab; // tab to switch to after this frame's tab bar
static float s_tabs_width = 0.0f;
static float s_bottom_row_width = 0.0f;
static float s_below_tabs_height = 0.0f;
static ImGuiWindow *s_content_window = nullptr; // the open tab's scroll region

static std::string s_capture_tab;
static ImGuiWindow *s_capture_root = nullptr;
static bool s_capture_logging = false;
static int s_item_log_offset = 0;
static ImGuiID s_info_id = 0;
static std::string s_info_label;
static ImRect s_info_rect;
static bool s_use_info_item = false;
static ImGuiID s_capture_section = 0;
static bool s_in_rich = false;
static ItemRef s_rich_item;
static int s_rich_log_offset = 0;

static char s_query[256] = "";
static bool s_focus_query = false;
static bool s_dropdown_suppressed = false;
static bool s_dropdown_hovered = false;
static int s_highlight = 0;
static bool s_scroll_to_highlight = false;

static bool s_jump_active = false;
static SearchEntry s_jump;
static int s_jump_frames = 0;
static int s_jump_scrolls = 0;
static bool s_jump_watching = false;
static bool s_jump_found = false;
static ImRect s_jump_rect;
static std::string s_flash_tab;
static ImVec2 s_flash_min; // relative to the tab's scroll region content
static ImVec2 s_flash_max;
static double s_flash_start = -1.0;
static TrackerControl s_tracker_jump = TRACKER_CONTROL_NONE; // waits for the tracker to pick it up
static TrackerControl s_tracker_flash = TRACKER_CONTROL_NONE;
static double s_tracker_flash_start = 0.0;

// ---------------------------------------------------------------------------------------------------
// Text helpers
// ---------------------------------------------------------------------------------------------------

static std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char) s[a])) a++;
    while (b > a && isspace((unsigned char) s[b - 1])) b--;
    return s.substr(a, b - a);
}

static std::string to_lower(const std::string &s) {
    std::string out = s;
    for (char &c: out) c = (char) tolower((unsigned char) c);
    return out;
}

static bool is_useful_label(const std::string &s) {
    int alnum = 0;
    for (char c: s) {
        if (isalnum((unsigned char) c)) alnum++;
    }
    return alnum >= 2;
}

static std::string first_line(const std::string &s) {
    size_t nl = s.find('\n');
    return trim(nl == std::string::npos ? s : s.substr(0, nl));
}

// The visible part of an ImGui label ("Name##id" -> "Name").
static std::string visible_label(const char *label) {
    const char *end = ImGui::FindRenderedTextEnd(label);
    return trim(std::string(label, end));
}

static std::string log_since(int offset) {
    ImGuiContext &g = *GImGui;
    if (!s_capture_logging || offset < 0 || offset > g.LogBuffer.size()) return "";
    return std::string(g.LogBuffer.begin() + offset, g.LogBuffer.end());
}

// The name of a widget from what it logged: the last line, without the "{value}" ImGui logs for
// combos, sliders and drags or the "[x]" of checkboxes.
static std::string label_from_log(const std::string &logged) {
    std::string cleaned;
    int brace_depth = 0;
    for (char c: logged) {
        if (c == '{') brace_depth++;
        else if (c == '}' && brace_depth > 0) brace_depth--;
        else if (brace_depth == 0) cleaned += c;
    }
    std::string last;
    size_t start = 0;
    while (start <= cleaned.size()) {
        size_t nl = cleaned.find('\n', start);
        std::string line = trim(cleaned.substr(start, nl == std::string::npos ? std::string::npos : nl - start));
        if (line.rfind("[x]", 0) == 0 || line.rfind("[ ]", 0) == 0 || line.rfind("[~]", 0) == 0) {
            line = trim(line.substr(3));
        }
        if (!line.empty()) last = line;
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    std::string collapsed;
    for (char c: last) {
        if (c == ' ' && !collapsed.empty() && collapsed.back() == ' ') continue;
        collapsed += c;
    }
    return collapsed;
}

// A rich tooltip's logged text, one trimmed line per line, without separator lines.
static std::string rich_text_from_log(const std::string &logged) {
    std::string out;
    size_t start = 0;
    while (start <= logged.size()) {
        size_t nl = logged.find('\n', start);
        std::string line = trim(logged.substr(start, nl == std::string::npos ? std::string::npos : nl - start));
        bool only_dashes = !line.empty() && line.find_first_not_of('-') == std::string::npos;
        if (!line.empty() && !only_dashes) {
            if (!out.empty()) out += '\n';
            out += line;
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------
// Index building
// ---------------------------------------------------------------------------------------------------

static void rect_relative_to_content(const ImRect &rect, ImVec2 *out_min, ImVec2 *out_max) {
    ImVec2 origin(0.0f, 0.0f);
    if (s_content_window) {
        origin = ImVec2(s_content_window->Pos.x - s_content_window->Scroll.x,
                        s_content_window->Pos.y - s_content_window->Scroll.y);
    }
    *out_min = ImVec2(rect.Min.x - origin.x, rect.Min.y - origin.y);
    *out_max = ImVec2(rect.Max.x - origin.x, rect.Max.y - origin.y);
}

// The widget the tooltip being recorded belongs to.
static ItemRef resolve_item() {
    ItemRef ref;
    if (s_use_info_item) {
        // settings_tooltip_wanted_if(): the tooltip covers several items, named by the labeled one.
        s_use_info_item = false;
        ref.id = s_info_id;
        ref.label = s_info_label;
        rect_relative_to_content(s_info_rect, &ref.rel_min, &ref.rel_max);
        return ref;
    }
    ImGuiContext &g = *GImGui;
    ref.id = g.LastItemData.ID;
    rect_relative_to_content(g.LastItemData.Rect, &ref.rel_min, &ref.rel_max);
    if (ref.id != 0 && ref.id == s_info_id) ref.label = s_info_label;
    else ref.label = label_from_log(log_since(s_item_log_offset));
    return ref;
}

static void record_tooltip(const ItemRef &item, const std::string &text) {
    if (item.id != 0) {
        for (auto it = s_building.rbegin(); it != s_building.rend(); ++it) {
            if (it->tab != s_capture_tab) break;
            if (it->id == item.id) {
                if (it->tooltip.empty()) {
                    it->tooltip = text;
                    return;
                }
                break;
            }
        }
    }
    SearchEntry entry;
    entry.tab = s_capture_tab;
    entry.label = is_useful_label(item.label) ? item.label : first_line(text);
    entry.tooltip = text;
    entry.id = item.id;
    entry.rel_min = item.rel_min;
    entry.rel_max = item.rel_max;
    entry.anchor = item.rel_min;
    entry.section = s_capture_section;
    if (!entry.label.empty()) s_building.push_back(entry);
}

static void begin_tab_capture(const char *label) {
    ImGuiContext &g = *GImGui;
    s_capture_tab = label;
    s_indexed_tabs.push_back(label);
    s_capture_root = g.CurrentWindow ? g.CurrentWindow->RootWindow : nullptr;
    s_info_id = 0;
    s_info_label.clear();
    s_info_rect = ImRect();
    s_use_info_item = false;
    s_item_log_offset = 0;
    s_capture_section = 0;
    s_capture_logging = false;
    if (!g.LogEnabled) {
        // Logging also opens collapsed tree nodes for the frame, so collapsed sections get indexed.
        ImGui::LogToBuffer();
        s_capture_logging = g.LogEnabled;
    }
    g.TestEngineHookItems = true;
}

static void end_tab_capture() {
    if (s_capture_tab.empty()) return;
    ImGuiContext &g = *GImGui;
    if (s_in_rich) {
        ImGui::EndGroup();
        s_in_rich = false;
    }
    if (s_capture_logging) ImGui::LogFinish();
    s_capture_logging = false;
    g.TestEngineHookItems = false;
    s_capture_tab.clear();
    s_capture_root = nullptr;
}

static void finish_index() {
    s_index.clear();
    for (const auto &entry: s_building) {
        bool duplicate = false;
        for (const auto &kept: s_index) {
            if (kept.tab == entry.tab && kept.label == entry.label && kept.tooltip == entry.tooltip) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            s_index.push_back(entry);
        } else if (!entry.keywords.empty()) {
            for (auto &kept: s_index) {
                if (kept.tab == entry.tab && kept.label == entry.label && kept.tooltip == entry.tooltip) {
                    if (!kept.keywords.empty()) kept.keywords += '\n';
                    kept.keywords += entry.keywords;
                    break;
                }
            }
        }
    }
    // A labeled widget without a tooltip is dropped when the same name already has one in that tab.
    std::vector<std::string> named_with_tooltip;
    for (const auto &entry: s_index) {
        if (!entry.tooltip.empty()) named_with_tooltip.push_back(entry.tab + '\n' + entry.label);
    }
    s_index.erase(std::remove_if(s_index.begin(), s_index.end(), [&](const SearchEntry &entry) {
        return entry.tooltip.empty() && entry.keywords.empty() &&
               std::find(named_with_tooltip.begin(), named_with_tooltip.end(), entry.tab + '\n' + entry.label) !=
               named_with_tooltip.end();
    }), s_index.end());
    s_building.clear();
    s_phase = INDEX_IDLE;
    // No tab was drawn (the window opened collapsed): try again once a tab shows up.
    if (s_index.empty() && s_retry_allowed) s_retry_pending = true;
    s_retry_allowed = false;
}

static void queue_tab_selection() {
    if (s_select_tab.empty()) return;
    ImGuiTabBar *bar = s_tab_bar_id ? ImGui::TabBarFindByID(s_tab_bar_id) : nullptr;
    for (const auto &tab: s_tabs) {
        if (tab.label != s_select_tab) continue;
        ImGuiTabItem *item = bar ? ImGui::TabBarFindTabByID(bar, tab.id) : nullptr;
        if (item) ImGui::TabBarQueueFocus(bar, item);
        break;
    }
    s_select_tab.clear();
}

static void start_index() {
    end_tab_capture();
    s_building.clear();
    s_indexed_tabs.clear();
    s_original_tab.clear();
    s_index_frames = 0;
    s_phase = INDEX_WAIT;
}

void settings_search_on_open() {
    if (s_phase != INDEX_IDLE) {
        // Opened during a background build: the window stays hidden until it's done, then takes focus.
        ImGui::SetNextWindowFocus();
        return;
    }
    if (!s_index.empty()) return;
    s_retry_allowed = true;
    s_retry_pending = false;
    start_index();
}

void settings_search_on_close() {
    s_index_stale = true;
}

bool settings_search_background_frame(const char *window_name, bool *starting) {
    *starting = false;
    if (s_phase != INDEX_IDLE) return true;
    if (!s_index_stale) return false;
    // Waits one frame after a close, so focus has left the window before it is laid out hidden again.
    ImGuiWindow *window = ImGui::FindWindowByName(window_name);
    if (window && window->WasActive) return false;
    s_index_stale = false;
    s_retry_allowed = true;
    s_retry_pending = false;
    start_index();
    *starting = true;
    return true;
}

bool settings_search_collapsing_header(const char *label) {
    const ImGuiID id = ImGui::GetID(label);
    if (s_jump_active && s_jump.section == id) ImGui::SetNextItemOpen(true);
    // The header itself belongs to no section, the widgets after it do.
    s_capture_section = 0;
    const bool open = ImGui::CollapsingHeader(label);
    if (s_capture_tab.empty()) return open;
    // Logging doesn't open collapsing headers, so the contents are drawn regardless while indexing.
    s_capture_section = id;
    return true;
}

// ---------------------------------------------------------------------------------------------------
// Jumping to a chosen result
// ---------------------------------------------------------------------------------------------------

static void end_jump_watch() {
    if (!s_jump_watching) return;
    s_jump_watching = false;
    if (s_capture_tab.empty()) GImGui->TestEngineHookItems = false;
}

// Scrolls the settings window to the chosen setting once its tab is open, then starts the flash.
static void update_jump(const std::string &open_tab) {
    if (!s_jump_active) return;
    s_jump_frames++;
    if (open_tab != s_jump.tab) {
        if (s_jump_frames > SEARCH_JUMP_MAX_FRAMES) s_jump_active = false;
        return;
    }
    ImGuiWindow *window = GImGui->CurrentWindow;
    const ImVec2 origin(window->Pos.x - window->Scroll.x, window->Pos.y - window->Scroll.y);
    ImVec2 shift(0.0f, 0.0f);
    if (s_jump_found) {
        // The layout can differ from when the index was built, so follow where the widget is now.
        shift = ImVec2(s_jump_rect.Min.x - origin.x - s_jump.anchor.x, s_jump_rect.Min.y - origin.y - s_jump.anchor.y);
    } else if (s_jump.id != 0) {
        // The widget isn't drawn right now (e.g. its parent setting is off): only the tab is switched.
        s_jump_active = false;
        return;
    }
    s_jump_found = false;
    const ImRect target(origin.x + s_jump.rel_min.x + shift.x, origin.y + s_jump.rel_min.y + shift.y,
                        origin.x + s_jump.rel_max.x + shift.x, origin.y + s_jump.rel_max.y + shift.y);
    ImGui::ScrollToRectEx(window, target, ImGuiScrollFlags_KeepVisibleEdgeX | ImGuiScrollFlags_AlwaysCenterY);

    s_flash_tab = s_jump.tab;
    s_flash_min = ImVec2(target.Min.x - origin.x, target.Min.y - origin.y);
    s_flash_max = ImVec2(target.Max.x - origin.x, target.Max.y - origin.y);
    s_flash_start = ImGui::GetTime();
    if (++s_jump_scrolls >= SEARCH_JUMP_SCROLL_FRAMES) s_jump_active = false;
}

// How visible a flash still is: it holds briefly, then fades out. 0 once it is over.
static float flash_alpha(double start) {
    const float elapsed = (float) (ImGui::GetTime() - start);
    const float hold = SEARCH_FLASH_SECONDS / 3.0f;
    if (elapsed >= SEARCH_FLASH_SECONDS) return 0.0f;
    return elapsed < hold ? 1.0f : 1.0f - (elapsed - hold) / (SEARCH_FLASH_SECONDS - hold);
}

static void draw_flash_frame(ImDrawList *draw_list, const ImVec2 &item_min, const ImVec2 &item_max, float alpha) {
    const ImGuiStyle &style = ImGui::GetStyle();
    const ImVec2 min(item_min.x - style.FramePadding.x, item_min.y - style.FramePadding.y);
    const ImVec2 max(item_max.x + style.FramePadding.x, item_max.y + style.FramePadding.y);
    ImVec4 color = ImGui::GetStyleColorVec4(ImGuiCol_NavCursor);
    color.w = 0.25f * alpha;
    draw_list->AddRectFilled(min, max, ImGui::GetColorU32(color), style.FrameRounding);
    color.w = alpha;
    draw_list->AddRect(min, max, ImGui::GetColorU32(color), style.FrameRounding, 0, 2.0f);
}

// The flash around the chosen setting.
static void draw_flash(const std::string &open_tab) {
    if (s_flash_start < 0.0) return;
    const float alpha = flash_alpha(s_flash_start);
    if (open_tab != s_flash_tab || alpha <= 0.0f) {
        s_flash_start = -1.0;
        return;
    }

    ImGuiWindow *window = GImGui->CurrentWindow;
    const ImVec2 origin(window->Pos.x - window->Scroll.x, window->Pos.y - window->Scroll.y);
    // The scroll region has no padding of its own, so the frame may reach into the window's padding.
    const float pad_x = window->ParentWindow ? window->ParentWindow->WindowPadding.x : 0.0f;
    window->DrawList->PushClipRect(ImVec2(window->Pos.x - pad_x, window->Pos.y),
                                   ImVec2(window->Pos.x + window->Size.x + pad_x, window->Pos.y + window->Size.y));
    draw_flash_frame(window->DrawList, ImVec2(origin.x + s_flash_min.x, origin.y + s_flash_min.y),
                     ImVec2(origin.x + s_flash_max.x, origin.y + s_flash_max.y), alpha);
    window->DrawList->PopClipRect();
}

// ---------------------------------------------------------------------------------------------------
// Controls outside the settings window (the bar below the tracker map)
// ---------------------------------------------------------------------------------------------------

void settings_search_clear_tracker_controls() {
    s_tracker_controls.clear();
}

void settings_search_add_tracker_control(TrackerControl control, const char *place, const char *label,
                                         const char *tooltip, const char *keywords) {
    SearchEntry entry;
    entry.tab = place;
    entry.label = label;
    entry.tooltip = tooltip;
    entry.keywords = keywords;
    entry.id = 0;
    entry.tracker_control = control;
    s_tracker_controls.push_back(entry);
}

TrackerControl settings_search_take_tracker_jump() {
    const TrackerControl control = s_tracker_jump;
    s_tracker_jump = TRACKER_CONTROL_NONE;
    if (control != TRACKER_CONTROL_NONE) {
        s_tracker_flash = control;
        s_tracker_flash_start = ImGui::GetTime();
    }
    return control;
}

void settings_search_flash_tracker_control(TrackerControl control) {
    if (control == TRACKER_CONTROL_NONE || control != s_tracker_flash) return;
    const float alpha = flash_alpha(s_tracker_flash_start);
    if (alpha <= 0.0f) {
        s_tracker_flash = TRACKER_CONTROL_NONE;
        return;
    }
    // A menu that just opened is laid out hidden first, and its position isn't final yet.
    if (GImGui->CurrentWindow->Hidden) return;
    // The foreground list isn't clipped to the bar, which is only as tall as its buttons.
    draw_flash_frame(ImGui::GetForegroundDrawList(), ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), alpha);
}

float settings_search_window_height() {
    return std::min(SETTINGS_WINDOW_MAX_HEIGHT,
                    ImGui::GetMainViewport()->WorkSize.y - ImGui::GetStyle().DisplaySafeAreaPadding.y * 2.0f);
}

void settings_search_prepare_window(const char *window_name) {
    ImGuiWindow *window = ImGui::FindWindowByName(window_name);
    const float height = settings_search_window_height();
    float min_width = 0.0f;
    float max_width = FLT_MAX;
    if (window && s_bottom_row_width > 0.0f) {
        const float content_scrollbar = s_content_window ? s_content_window->ScrollbarSizes.x : 0.0f;
        min_width = max_width = std::max(s_tabs_width, s_bottom_row_width) + window->WindowPadding.x * 2.0f +
                                window->ScrollbarSizes.x + content_scrollbar;
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(min_width, height), ImVec2(max_width, height));
    if (s_phase == INDEX_IDLE) return;
    // Begin() counts this down by one before using it, so 2 keeps the window hidden for this frame
    // while its widgets are still laid out.
    if (window) window->HiddenFramesCannotSkipItems = 2;
}

bool settings_search_tab_begin(const char *label, ImGuiTabItemFlags flags) {
    end_tab_capture();
    end_jump_watch();
    bool open = ImGui::BeginTabItem(label, nullptr, flags);

    ImGuiTabBar *bar = GImGui->CurrentTabBar;
    if (bar && bar->LastTabItemIdx >= 0 && bar->LastTabItemIdx < bar->Tabs.Size) {
        s_tab_bar_id = bar->ID;
        s_tabs_width = bar->WidthAllTabsIdeal;
        ImGuiID tab_id = bar->Tabs[bar->LastTabItemIdx].ID;
        bool known = false;
        for (auto &tab: s_tabs) {
            if (tab.label == label) {
                tab.id = tab_id;
                known = true;
                break;
            }
        }
        if (!known) s_tabs.push_back({label, tab_id});
    }

    if (open) {
        s_open_tab = label;
        if (s_phase == INDEX_RUN &&
            std::find(s_indexed_tabs.begin(), s_indexed_tabs.end(), label) == s_indexed_tabs.end()) {
            begin_tab_capture(label);
        }
        const float height = std::max(ImGui::GetContentRegionAvail().y - s_below_tabs_height, SETTINGS_TAB_MIN_HEIGHT);
        ImGui::BeginChild("##tab_content", ImVec2(0.0f, height));
        s_content_window = ImGui::GetCurrentWindow();
        if (s_jump_active && s_jump.id != 0 && s_jump.tab == label && s_capture_tab.empty()) {
            // The ItemAdd hook reports where the chosen widget is drawn this frame.
            s_jump_watching = true;
            s_jump_found = false;
            GImGui->TestEngineHookItems = true;
        }
    }
    return open;
}

void settings_search_tab_end() {
    end_tab_capture();
    end_jump_watch();
    if (s_phase == INDEX_IDLE) {
        update_jump(s_open_tab);
        draw_flash(s_open_tab);
    }
    ImGui::EndChild();
    ImGui::EndTabItem();
}

void settings_search_set_bottom_row_width(float width) {
    s_bottom_row_width = width;
}

void settings_search_set_below_tabs_height(float height) {
    s_below_tabs_height = height;
}

void settings_search_tabs_end() {
    end_tab_capture();
    end_jump_watch();
    const std::string open_tab = s_open_tab;
    s_open_tab.clear();

    switch (s_phase) {
        case INDEX_IDLE:
            if (s_retry_pending && !open_tab.empty()) {
                s_retry_pending = false;
                start_index();
            }
            break;
        case INDEX_WAIT:
            s_phase = INDEX_RUN;
            break;
        case INDEX_RUN: {
            s_index_frames++;
            if (s_original_tab.empty()) s_original_tab = open_tab;
            std::string next;
            for (const auto &tab: s_tabs) {
                if (std::find(s_indexed_tabs.begin(), s_indexed_tabs.end(), tab.label) == s_indexed_tabs.end()) {
                    next = tab.label;
                    break;
                }
            }
            if (!next.empty() && s_index_frames < SEARCH_MAX_INDEX_FRAMES) {
                s_select_tab = next;
            } else {
                s_select_tab = s_original_tab;
                s_phase = INDEX_RESTORE;
            }
            break;
        }
        case INDEX_RESTORE:
            s_index_frames++;
            if (open_tab == s_original_tab || s_original_tab.empty() || s_index_frames >= SEARCH_MAX_INDEX_FRAMES) {
                finish_index();
            }
            break;
    }
    queue_tab_selection();
}

// ---------------------------------------------------------------------------------------------------
// Tooltip helpers
// ---------------------------------------------------------------------------------------------------

bool settings_tooltip_wanted(ImGuiHoveredFlags flags) {
    if (!s_capture_tab.empty()) {
        s_use_info_item = false;
        return true;
    }
    return ImGui::IsItemHovered(flags);
}

bool settings_tooltip_wanted_if(bool hovered) {
    if (!s_capture_tab.empty()) {
        s_use_info_item = true;
        return true;
    }
    return hovered;
}

void settings_tooltip(const char *text) {
    if (s_capture_tab.empty()) {
        ImGui::SetTooltip("%s", text);
        return;
    }
    record_tooltip(resolve_item(), text ? trim(text) : "");
}

bool settings_rich_tooltip_begin() {
    if (s_capture_tab.empty()) return ImGui::BeginTooltip();
    // While indexing, the tooltip's widgets are drawn into the hidden settings window instead, where
    // the log picks up their text.
    s_rich_item = resolve_item();
    s_rich_log_offset = GImGui->LogBuffer.size();
    s_in_rich = true;
    ImGui::BeginGroup();
    return true;
}

void settings_rich_tooltip_end() {
    if (!s_in_rich) {
        ImGui::EndTooltip();
        return;
    }
    ImGui::EndGroup();
    s_in_rich = false;
    record_tooltip(s_rich_item, rich_text_from_log(log_since(s_rich_log_offset)));
}

void settings_search_keyword(const char *owner_label, const char *keyword) {
    if (s_capture_tab.empty() || !owner_label || !keyword) return;
    // The widget's own result (e.g. a key button labeled "F11") is replaced by the owner's.
    const ImGuiID item_id = GImGui->LastItemData.ID;
    if (item_id != 0) {
        s_building.erase(std::remove_if(s_building.begin(), s_building.end(), [&](const SearchEntry &entry) {
            return entry.tab == s_capture_tab && entry.id == item_id;
        }), s_building.end());
    }
    ImVec2 item_min, item_max;
    rect_relative_to_content(GImGui->LastItemData.Rect, &item_min, &item_max);
    const std::string owner = trim(owner_label);
    for (auto it = s_building.rbegin(); it != s_building.rend(); ++it) {
        if (it->tab != s_capture_tab) break;
        if (it->label == owner) {
            if (keyword[0] != '\0') {
                if (!it->keywords.empty()) it->keywords += '\n';
                it->keywords += keyword;
            }
            if (it->id == 0 && item_id != 0) {
                // A plain-text name: the jump follows this widget and highlights both.
                it->id = item_id;
                it->anchor = item_min;
                it->rel_min = ImVec2(std::min(it->rel_min.x, item_min.x), std::min(it->rel_min.y, item_min.y));
                it->rel_max = ImVec2(std::max(it->rel_max.x, item_max.x), std::max(it->rel_max.y, item_max.y));
            }
            return;
        }
    }
    if (keyword[0] == '\0') return;
    SearchEntry entry;
    entry.tab = s_capture_tab;
    entry.label = owner;
    entry.keywords = keyword;
    entry.id = item_id;
    entry.rel_min = item_min;
    entry.rel_max = item_max;
    entry.anchor = item_min;
    entry.section = s_capture_section;
    if (!entry.label.empty()) s_building.push_back(entry);
}

// ---------------------------------------------------------------------------------------------------
// ImGui test-engine hooks (declared in imgui_internal.h under IMGUI_ENABLE_TEST_ENGINE)
// ---------------------------------------------------------------------------------------------------

void ImGuiTestEngineHook_ItemAdd(ImGuiContext *ctx, ImGuiID id, const ImRect &, const ImGuiLastItemData *) {
    if (id == 0) return;
    if (s_jump_watching && id == s_jump.id) {
        // LastItemData.Rect is what the index stored too (the rect passed in is the nav rect).
        s_jump_found = true;
        s_jump_rect = ctx->LastItemData.Rect;
    }
    if (s_capture_logging) s_item_log_offset = ctx->LogBuffer.size();
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext *ctx, ImGuiID id, const char *label, ImGuiItemStatusFlags) {
    if (s_capture_tab.empty() || label == nullptr || id == 0) return;
    ImGuiWindow *window = ctx->CurrentWindow;
    if (window == nullptr || window->RootWindow != s_capture_root || id == window->ID) return;
    std::string text = visible_label(label);
    if (!is_useful_label(text)) return;
    s_info_id = id;
    s_info_label = text;
    s_info_rect = ctx->LastItemData.Rect;

    SearchEntry entry;
    entry.tab = s_capture_tab;
    entry.label = text;
    entry.id = id;
    rect_relative_to_content(s_info_rect, &entry.rel_min, &entry.rel_max);
    entry.anchor = entry.rel_min;
    entry.section = s_capture_section;
    s_building.push_back(entry);
}

void ImGuiTestEngineHook_Log(ImGuiContext *, const char *, ...) {
}

const char *ImGuiTestEngine_FindItemDebugLabel(ImGuiContext *, ImGuiID) {
    return nullptr;
}

// ---------------------------------------------------------------------------------------------------
// Search bar + dropdown
// ---------------------------------------------------------------------------------------------------

static std::vector<std::string> query_words() {
    std::vector<std::string> words;
    std::string lower = to_lower(s_query);
    size_t start = 0;
    while (start < lower.size()) {
        size_t space = lower.find(' ', start);
        std::string word = lower.substr(start, space == std::string::npos ? std::string::npos : space - start);
        if (!word.empty()) words.push_back(word);
        if (space == std::string::npos) break;
        start = space + 1;
    }
    return words;
}

// Every word has to appear in the name, tooltip or tab. Name matches come first. In both groups the few
// tracker controls lead, which would otherwise get lost between the settings.
static std::vector<const SearchEntry *> find_results(const std::vector<std::string> &words) {
    std::vector<const SearchEntry *> name_hits;
    std::vector<const SearchEntry *> other_hits;
    std::vector<const SearchEntry *> entries;
    for (const auto &entry: s_tracker_controls) entries.push_back(&entry);
    for (const auto &entry: s_index) entries.push_back(&entry);
    for (const SearchEntry *candidate: entries) {
        const SearchEntry &entry = *candidate;
        std::string label = to_lower(entry.label);
        std::string tooltip = to_lower(entry.tooltip);
        std::string tab = to_lower(entry.tab);
        std::string keywords = to_lower(entry.keywords);
        bool all = true;
        bool all_in_label = true;
        for (const auto &word: words) {
            bool in_label = label.find(word) != std::string::npos;
            if (!in_label) all_in_label = false;
            if (!in_label && tooltip.find(word) == std::string::npos && tab.find(word) == std::string::npos &&
                keywords.find(word) == std::string::npos) {
                all = false;
                break;
            }
        }
        if (!all) continue;
        (all_in_label ? name_hits : other_hits).push_back(candidate);
    }
    name_hits.insert(name_hits.end(), other_hits.begin(), other_hits.end());
    return name_hits;
}

// The line to show under a result: a matching keyword line, else the first tooltip line containing a
// search word, else the first tooltip line.
static std::string snippet_for(const SearchEntry &entry, const std::vector<std::string> &words) {
    size_t kw_start = 0;
    while (kw_start < entry.keywords.size()) {
        size_t nl = entry.keywords.find('\n', kw_start);
        std::string line = entry.keywords.substr(kw_start, nl == std::string::npos ? std::string::npos : nl - kw_start);
        std::string lower = to_lower(line);
        for (const auto &word: words) {
            if (lower.find(word) != std::string::npos) return line;
        }
        if (nl == std::string::npos) break;
        kw_start = nl + 1;
    }
    if (entry.tooltip.empty()) return "";
    size_t start = 0;
    while (start <= entry.tooltip.size()) {
        size_t nl = entry.tooltip.find('\n', start);
        std::string line = entry.tooltip.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        std::string lower = to_lower(line);
        for (const auto &word: words) {
            size_t hit = lower.find(word);
            if (hit == std::string::npos) continue;
            // Starts at the sentence holding the match, so it isn't cut off before the match.
            size_t sentence = lower.rfind(". ", hit);
            if (sentence == std::string::npos) return trim(line);
            return "..." + trim(line.substr(sentence + 2));
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return first_line(entry.tooltip);
}

static void choose_result(const SearchEntry &entry) {
    if (entry.tracker_control != TRACKER_CONTROL_NONE) {
        s_tracker_jump = entry.tracker_control;
        s_dropdown_suppressed = true;
        ImGui::ClearActiveID();
        return;
    }
    s_select_tab = entry.tab;
    queue_tab_selection();
    s_jump = entry;
    s_jump_active = true;
    s_jump_frames = 0;
    s_jump_scrolls = 0;
    s_jump_found = false;
    s_dropdown_suppressed = true;
    ImGui::ClearActiveID();
}

static void draw_dropdown(const ImVec2 &pos, float width, bool input_active, bool enter_pressed) {
    std::vector<std::string> words = query_words();
    std::vector<const SearchEntry *> results = find_results(words);
    const int shown = std::min((int) results.size(), SEARCH_MAX_RESULTS);
    if (s_highlight >= shown) s_highlight = shown > 0 ? shown - 1 : 0;

    if (input_active && shown > 0) {
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
            s_highlight = (s_highlight + 1) % shown;
            s_scroll_to_highlight = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
            s_highlight = (s_highlight + shown - 1) % shown;
            s_scroll_to_highlight = true;
        }
    }

    const ImGuiStyle &style = ImGui::GetStyle();
    const float line_h = ImGui::GetTextLineHeight();
    const float row_h = line_h * 2.0f + style.ItemInnerSpacing.y;
    float content_h = shown > 0 ? shown * (row_h + style.ItemSpacing.y) : line_h + style.ItemSpacing.y;
    if ((int) results.size() > shown) content_h += line_h + style.ItemSpacing.y;
    const float height = std::min(content_h + style.WindowPadding.y * 2.0f, SEARCH_DROPDOWN_MAX_HEIGHT);

    ImGui::SetNextWindowPos(pos);
    ImGui::SetNextWindowSize(ImVec2(width, height));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoCollapse;
    ImGui::Begin("##SettingsSearchResults", nullptr, flags);
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    // A result held down with the mouse is the active item, which would otherwise count as not hovered
    // and close the dropdown before the click is released.
    s_dropdown_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows |
                                                ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);

    int chosen = -1;
    if (shown == 0) {
        ImGui::TextDisabled("No settings match.");
    }
    const ImVec4 dim = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    for (int r = 0; r < shown; r++) {
        const SearchEntry &entry = *results[r];
        ImGui::PushID(r);
        const ImVec2 top_left = ImGui::GetCursorScreenPos();
        if (ImGui::Selectable("##result", r == s_highlight, ImGuiSelectableFlags_None, ImVec2(0.0f, row_h))) {
            chosen = r;
        }
        if (ImGui::IsItemHovered()) {
            if (ImGui::GetIO().MouseDelta.x != 0.0f || ImGui::GetIO().MouseDelta.y != 0.0f) s_highlight = r;
            if (!entry.tooltip.empty() && ImGui::BeginTooltip()) {
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * SEARCH_TOOLTIP_WRAP_EMS);
                ImGui::TextUnformatted(entry.tooltip.c_str());
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
        }
        if (r == s_highlight && s_scroll_to_highlight) {
            ImGui::SetScrollHereY(0.5f);
            s_scroll_to_highlight = false;
        }

        const float right = ImGui::GetItemRectMax().x;
        ImDrawList *draw_list = ImGui::GetWindowDrawList();
        const float tab_w = ImGui::CalcTextSize(entry.tab.c_str()).x;
        const float label_right = right - tab_w - style.ItemSpacing.x * 2.0f;
        ImGui::RenderTextEllipsis(draw_list, top_left, ImVec2(label_right, top_left.y + line_h), label_right,
                                  entry.label.c_str(), nullptr, nullptr);
        draw_list->AddText(ImVec2(right - tab_w, top_left.y), ImGui::GetColorU32(dim), entry.tab.c_str());
        std::string snippet = snippet_for(entry, words);
        if (!snippet.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, dim);
            const ImVec2 line2(top_left.x + style.IndentSpacing * 0.5f, top_left.y + line_h + style.ItemInnerSpacing.y);
            ImGui::RenderTextEllipsis(draw_list, line2, ImVec2(right, line2.y + line_h), right, snippet.c_str(),
                                      nullptr, nullptr);
            ImGui::PopStyleColor();
        }
        ImGui::PopID();
    }
    if ((int) results.size() > shown) {
        ImGui::TextDisabled("%d more - type more to narrow it down.", (int) results.size() - shown);
    }

    if (chosen < 0 && enter_pressed && shown > 0) chosen = s_highlight;
    ImGui::End();

    if (chosen >= 0) choose_result(*results[chosen]);
}

void settings_search_bar() {
    const ImGuiIO &io = ImGui::GetIO();
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) &&
        (io.KeyCtrl || io.KeySuper) && ImGui::IsKeyPressed(ImGuiKey_F, false)) {
        s_focus_query = true;
    }

    // Right-aligned, with the clear button on its left (its space is kept so the bar doesn't move).
    const ImGuiStyle &style = ImGui::GetStyle();
    const float clear_w = ImGui::CalcTextSize("X").x + style.FramePadding.x * 2.0f;
    const float total_w = clear_w + style.ItemSpacing.x + SEARCH_BAR_WIDTH;
    const float avail = ImGui::GetContentRegionAvail().x;
    if (avail > total_w) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - total_w);

    if (s_query[0] != '\0') {
        if (ImGui::Button("X##ClearSettingsSearch")) {
            s_query[0] = '\0';
            s_highlight = 0;
            s_focus_query = true;
        }
        if (ImGui::IsItemHovered()) {
            char clear_tooltip[64];
            snprintf(clear_tooltip, sizeof(clear_tooltip), "Clear Search");
            ImGui::SetTooltip("%s", clear_tooltip);
        }
    } else {
        ImGui::Dummy(ImVec2(clear_w, ImGui::GetFrameHeight()));
    }
    ImGui::SameLine();

    ImGui::SetNextItemWidth(SEARCH_BAR_WIDTH);
    if (s_focus_query) {
        ImGui::SetKeyboardFocusHere();
        s_focus_query = false;
    }
    // ENTER deactivates the field during this call, so it is read from the return value.
    const bool enter_pressed = ImGui::InputTextWithHint("##SettingsSearch", "Search settings...", s_query,
                                                        sizeof(s_query), ImGuiInputTextFlags_EnterReturnsTrue);
    if (ImGui::IsItemEdited()) {
        s_highlight = 0;
        s_dropdown_suppressed = false;
    }
    const bool input_active = ImGui::IsItemActive();
    if (ImGui::IsItemActivated()) s_dropdown_suppressed = false;
    // The arrow keys pick results instead of moving keyboard navigation to the next field.
    if (input_active) GImGui->ActiveIdUsingNavDirMask |= (1 << ImGuiDir_Up) | (1 << ImGuiDir_Down);
    if (ImGui::IsItemHovered()) {
        char tooltip_buffer[768];
        snprintf(tooltip_buffer, sizeof(tooltip_buffer),
                 "Search every setting by its name, its tooltip or its tab (case-insensitive).\n"
                 "Several words must all match. Use the arrow keys and ENTER, or click a result,\n"
                 "to jump to it.\n"
                 "The tracker's Search, View, Settings and Notes controls are listed too.\n"
                 "Press Ctrl+F or Cmd+F to focus.\n\n"
                 "Settings that only show up while another setting is turned on are found\n"
                 "after closing and reopening the settings window with that setting on.");
        ImGui::SetTooltip("%s", tooltip_buffer);
    }
    const ImVec2 input_min = ImGui::GetItemRectMin();
    const ImVec2 input_max = ImGui::GetItemRectMax();

    const bool show = s_query[0] != '\0' && !s_dropdown_suppressed && s_phase == INDEX_IDLE &&
                      (input_active || enter_pressed || s_dropdown_hovered);
    if (show) {
        // Grows to the left, so its right edge lines up with the search bar.
        const float width = std::max(SEARCH_DROPDOWN_MIN_WIDTH, input_max.x - input_min.x);
        const float x = std::max(input_max.x - width, ImGui::GetWindowPos().x);
        draw_dropdown(ImVec2(x, input_max.y + 2.0f), width, input_active, enter_pressed);
    } else {
        s_dropdown_hovered = false;
    }
}
