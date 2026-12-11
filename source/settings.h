// Copyright (c) 2026 LNXSeus. All Rights Reserved.
//
// This project is proprietary software. You are granted a license to use the software as-is.
// You may not copy, distribute, modify, reverse-engineer, maintain a fork, or use this software
// or its source code in any way without the express written permission of the copyright holder.
//
// Created by Linus on 26.06.2025.
//

#ifndef SETTINGS_H
#define SETTINGS_H

#include "tracker.h"

#ifdef __cplusplus
extern "C" {
#endif


// Avoid including the full header
struct AppSettings;


/**
 * @brief Renders the GUI for the settings window within the tracker window using ImGui.
 * The controls stay the same with escape key to open and close.
 *
 * @param p_open Provides the 'X' button to close the window.
 * @param app_settings A pointer to the loaded application settings struct.
 * @param roboto_font A pointer to the loaded Roboto font.
 * @param t A pointer to the Tracker struct.
 * @param force_open_reason A pointer to the global enum that forces the window open.
 * @param p_temp_creator_open A pointer to the boolean controlling the template creator window.
 */
void settings_render_gui(bool *p_open, AppSettings *app_settings, ImFont *roboto_font, Tracker *t,
                         ForceOpenReason *force_open_reason, bool *p_temp_creator_open);

/**
 * @brief Draws the "Support Advancely" button with a pulsing pink fill, glow outline and periodic shine.
 *
 * @param label The button label.
 * @return true when the button was clicked.
 */
bool support_advancely_button(const char *label);


#ifdef __cplusplus
}
#endif

#endif //SETTINGS_H
