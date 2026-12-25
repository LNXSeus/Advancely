// Copyright (c) 2026 LNXSeus. All Rights Reserved.
//
// This project is proprietary software. You are granted a license to use the software as-is.
// You may not copy, distribute, modify, reverse-engineer, maintain a fork, or use this software
// or its source code in any way without the express written permission of the copyright holder.
//
// Created by Linus on 07.10.2026.
//

#ifndef SETTINGS_SEARCH_H
#define SETTINGS_SEARCH_H

#include "imgui/imgui.h"

// Every tooltip in the settings window goes through these helpers instead of ImGui directly, so the
// settings search can read the tooltip text of every setting without anyone hovering it. settings.cpp
// poisons ImGui::SetTooltip / BeginTooltip / EndTooltip, so a new tooltip can't skip them.

/**
 * @brief Replaces ImGui::IsItemHovered() in front of a settings tooltip.
 * @param flags The same flags ImGui::IsItemHovered() takes.
 * @return true when the tooltip of the last item should be built.
 */
bool settings_tooltip_wanted(ImGuiHoveredFlags flags = 0);

/**
 * @brief Like settings_tooltip_wanted(), for an item whose hover state was already worked out.
 * @param hovered Whether the item (or the items making it up) is hovered.
 * @return true when the tooltip should be built.
 */
bool settings_tooltip_wanted_if(bool hovered);

/**
 * @brief Replaces ImGui::SetTooltip("%s", text) for a settings tooltip.
 * @param text The finished tooltip text.
 */
void settings_tooltip(const char *text);

/**
 * @brief Replaces ImGui::BeginTooltip() for a settings tooltip drawn with separate widgets.
 * Always pair it with settings_rich_tooltip_end().
 */
bool settings_rich_tooltip_begin();

/**
 * @brief Replaces ImGui::EndTooltip() after settings_rich_tooltip_begin().
 */
void settings_rich_tooltip_end();

/**
 * @brief Makes the last widget findable by a value it shows (e.g. a hotkey's bound key), listed under
 * the setting it belongs to. Only does anything while the search index is being built. Call it even
 * with an empty keyword: the widget still replaces its own result and gives a plain-text owner a
 * position to jump to.
 * @param owner_label The name of the setting the result is listed under.
 * @param keyword The searchable text, shown under the result when it matches (e.g. "Key: F11"), or "".
 */
void settings_search_keyword(const char *owner_label, const char *keyword);

// The search index is built by showing every settings tab once while the settings window is hidden,
// reading the label and tooltip of each widget on the way. That happens while the window is closed
// (at startup and after every close), so opening it stays instant.

/**
 * @brief Call on the frame the settings window opens. Only builds the index (window hidden) when
 * there is none yet.
 */
void settings_search_on_open();

/**
 * @brief Call on the frame the settings window closes. The index is rebuilt in the background.
 */
void settings_search_on_close();

/**
 * @brief Call every frame while the settings window is closed.
 * @param window_name The exact name passed to ImGui::Begin().
 * @param starting Set to true on the first frame of a background build.
 * @return true when the closed window has to be laid out hidden this frame to build the index.
 */
bool settings_search_background_frame(const char *window_name, bool *starting);

/**
 * @brief Replaces ImGui::CollapsingHeader() in the settings window. Its contents are indexed even while
 * it is collapsed, and it opens when a search result inside it is chosen.
 * @param label The header label.
 * @return true when its contents should be drawn.
 */
bool settings_search_collapsing_header(const char *label);

/**
 * @brief Hides the settings window while the index is being built, keeps its width at whichever is
 * wider, the tabs or the bottom row, and fixes its height (capped by the screen). Call right before its
 * ImGui::Begin().
 * @param window_name The exact name passed to ImGui::Begin().
 */
void settings_search_prepare_window(const char *window_name);

/**
 * @brief The fixed height of the settings window: SETTINGS_WINDOW_MAX_HEIGHT, capped by the screen.
 */
float settings_search_window_height();

/**
 * @brief Replaces ImGui::BeginTabItem() for a tab of the settings window. An open tab's contents go
 * into their own scroll region, which fills the window down to the part below the tabs.
 * @param label The tab label.
 * @param flags The same flags ImGui::BeginTabItem() takes.
 * @return true when the tab is open, exactly like ImGui::BeginTabItem(). Close it with
 * settings_search_tab_end().
 */
bool settings_search_tab_begin(const char *label, ImGuiTabItemFlags flags = 0);

/**
 * @brief Replaces ImGui::EndTabItem() for a tab opened with settings_search_tab_begin().
 */
void settings_search_tab_end();

/**
 * @brief Call once per frame after the settings tab bar, whether or not it was drawn.
 */
void settings_search_tabs_end();

/**
 * @brief Sets the width the settings window's bottom row will have next frame. It, or the tabs' width
 * if wider, becomes the window width. Call once per frame inside the settings window.
 * @param width The bottom row width in pixels, without window padding.
 */
void settings_search_set_bottom_row_width(float width);

/**
 * @brief Sets the height of everything below the tab bar (supporters, bottom row, messages), measured
 * this frame. The open tab's scroll region leaves that much room next frame. Call once per frame
 * inside the settings window.
 * @param height The height in pixels, from below the tabs to the cursor after the last item.
 */
void settings_search_set_below_tabs_height(float height);

// The controls below the tracker map, which the settings search lists next to the settings.
enum TrackerControl {
    TRACKER_CONTROL_NONE,
    TRACKER_CONTROL_SEARCH,
    TRACKER_CONTROL_VIEW,
    TRACKER_CONTROL_ZOOM,
    TRACKER_CONTROL_RESET_CAMERA,
    TRACKER_CONTROL_LOCK_CAMERA,
    TRACKER_CONTROL_LOCK_LAYOUT,
    TRACKER_CONTROL_SELECTION_RECT,
    TRACKER_CONTROL_MANUAL_LAYOUT,
    TRACKER_CONTROL_VISIBILITY,
    TRACKER_CONTROL_SETTINGS,
    TRACKER_CONTROL_NOTES,
};

/**
 * @brief Removes every tracker control from the search, before adding them again.
 */
void settings_search_clear_tracker_controls();

/**
 * @brief Adds a tracker control to the search.
 * @param control The control a click on the result leads to.
 * @param place Where it is, shown in place of the tab (e.g. "Tracker > View").
 * @param label The name of the control.
 * @param tooltip Its tooltip text.
 * @param keywords Another name it should be found by, or "".
 */
void settings_search_add_tracker_control(TrackerControl control, const char *place, const char *label,
                                         const char *tooltip, const char *keywords);

/**
 * @brief The tracker control chosen in the search since the last call. Its flash starts with this call.
 * @return The control, or TRACKER_CONTROL_NONE.
 */
TrackerControl settings_search_take_tracker_jump();

/**
 * @brief Draws the flash around the last item if it is the control chosen in the search. Call right
 * after the control, every frame.
 * @param control The control that was just drawn.
 */
void settings_search_flash_tracker_control(TrackerControl control);

/**
 * @brief Draws the search bar and, below it, the dropdown of matching settings. Call inside the
 * settings window.
 */
void settings_search_bar();

#endif //SETTINGS_SEARCH_H
