// Copyright (c) 2026 LNXSeus. All Rights Reserved.
//
// This project is proprietary software. You are granted a license to use the software as-is.
// You may not copy, distribute, modify, reverse-engineer, maintain a fork, or use this software
// or its source code in any way without the express written permission of the copyright holder.
//
// Created by Linus on 24.06.2025.
//

#ifndef TRACKER_H
#define TRACKER_H

#include "main.h"
#include "data_structures.h"
#include "hermes_rotator.h"
#include "settings_utils.h" // For AppSettings
#include "coop_net.h" // For CoopCustomGoalModMsg

#include "imgui.h"

#ifdef _WIN32
#include <windows.h> // For PROCESS_INFORMATION
#else
#include <sys/types.h> // For pid_t
#include <semaphore.h> // For named semaphores (acting as mutexes)
#endif


#include "ipc_data.h" // For SharedData

#ifdef __cplusplus
#include <string>
#include <vector>  // Both used by the visual-selection key API below
#endif

#ifdef __cplusplus
extern "C" {
#endif // __cplusplus

// A simple structure for a texture cache entry
// To prevent loading the same SDL texture multiple times
typedef struct {
    char path[MAX_PATH_LENGTH]; // The path to the texture file
    SDL_Texture *texture; // The SDL_Texture object
    uint64_t file_hash; // Cache the hash to prevent reading disk during template re-init
} TextureCacheEntry;

typedef struct {
    char path[MAX_PATH_LENGTH]; // The path to the texture file
    AnimatedTexture *anim; // The SDL_Texture object
    uint64_t file_hash; // Cache the hash to prevent reading disk
} AnimatedTextureCacheEntry;

struct Tracker {
    SDL_Window *window; // The main overlay window
    SDL_Renderer *renderer; // The main overlay renderer

    // --- Overlay Process Management ---
#ifdef _WIN32
    PROCESS_INFORMATION overlay_process_info;
#else
    pid_t overlay_pid;
#endif

    // --- IPC Handles ---
#ifdef _WIN32
    HANDLE h_map_file;
    HANDLE h_mutex;
#else
    int shm_fd;
    sem_t *mutex;
#endif
    SharedData *p_shared_data; // Pointer to the mapped shared memory

    // --- Texture Cache ---
    TextureCacheEntry *texture_cache; // Array of texture cache entries
    int texture_cache_count; // Number of entries in the cache
    int texture_cache_capacity; // Maximum capacity of the cache
    AnimatedTextureCacheEntry *anim_cache; // Array of animated texture cache entries
    int anim_cache_count; // Number of entries in the cache
    int anim_cache_capacity; // Maximum capacity of the cache

    // --- Global Textures ---
    SDL_Texture *adv_bg; // Texture for the default advancement background.
    SDL_Texture *adv_bg_half_done; // Texture for partially completed advancement/stat backgrounds.
    SDL_Texture *adv_bg_done; // Texture for completed advancement/stat backgrounds.
    AnimatedTexture *adv_bg_anim; // Animated texture for the default advancement background
    AnimatedTexture *adv_bg_half_done_anim; // Animated texture for partially completed background
    AnimatedTexture *adv_bg_done_anim; // Animated texture for completed background

    // --- UI & Camera ---
    ImVec2 camera_offset; // The current panning offset of the main view.
    float zoom_level; // The current zoom level of the main view.
    float time_since_last_update; // Timer tracking seconds since the last data file update.
    bool layout_locked; // Flag to lock the grid layout width, preventing reflow on window resize.
    bool camera_locked; // Flag to ignore mouse wheel zooming and drag panning of the main view.
    bool sweep_enabled; // Left-drag on empty map sweeps manual checkboxes. Off disables the rectangle.

    // View menu shortcuts. The event handler only records the press; the toggles themselves happen
    // where the checkboxes are drawn, so a key and a click go through exactly the same code.
    bool view_reset_camera_pressed;
    bool view_lock_camera_pressed;
    bool view_lock_layout_pressed;
    bool view_toggle_manual_layout_pressed;
    bool view_toggle_sweep_pressed;
    // A shortcut changed one of those states, so the View menu opens to show it.
    bool view_menu_open_requested;
    // Whether the View menu is on screen right now. The event handler lets its own shortcuts
    // through while it is, so the menu it just opened does not swallow the next press.
    bool view_menu_popup_open;
    float locked_layout_width; // The saved width of the layout when it was locked.

    // --- UI State Flags ---
    bool is_hovering_scrollable_list; // Prevents main map zoom when scrolling a list
    bool map_interactions_blocked; // True when another window (settings, editor, welcome, updater, ...) covers the
    // map under the cursor; blocks checkbox toggles and list scrolling so clicks don't pass through.
    bool tracker_view_focused; // True when keyboard focus sits on the tracker's own view (map/info/controls) or
    // nowhere at all; gates the SPACE hotkey so it can't fire while settings/editor widgets are being navigated.
    bool notes_window_open; // Flag to control the visibility of the notes window.
    bool settings_button_pressed; // The control bar's "Settings" button was clicked, main.cpp owns the open flag.
    bool temp_creator_window_open; // Flag to control the visibility of the template creator window.
    bool is_temp_creator_focused; // Flag to track if the template creator window has focus.
    bool is_settings_focused; // Settings window has focus; Ctrl+F goes to its search bar instead.
    bool is_notes_focused; // Notes window has focus; its text box keeps Ctrl+S, which nothing there uses.
    bool is_visual_layout_editing; // Flag to enable drag-and-drop on the main map for manual goal placement
    GoalHidingMode pre_visual_edit_hiding_mode; // Goal hiding mode to restore when visual editing stops/cancels
    bool pre_visual_edit_use_manual_layout; // Manual Layout setting to restore when visual editing stops/cancels
    bool visual_layout_just_dragged; // Track active dragging in visual layout mode
    bool visual_layout_just_clicked; // Track click-to-select in visual layout mode (no drag)
    char visual_drag_root_name[192]; // Root name of the goal currently being dragged in visual layout
    char visual_drag_goal_type[32]; // Type of the goal being dragged ("Advancement", "Stat", "Multi-Stage Goal", etc.)
    char visual_drag_child_root_name[192];
    // Root name of the criterion/sub-stat being dragged (empty if dragging a parent)
    bool template_editor_has_unsaved_changes; // Communicated from the template editor to the settings window
    bool template_editor_is_editing;
    // True while a template is open in the editor; locks the Settings template dropdowns
    bool settings_has_unsaved_changes; // Communicated from settings to the quit confirmation popup
    bool quit_requested; // Set when user tries to quit with unsaved changes, triggers confirmation popup
    bool quit_popup_active;
    // True while the Unsaved Changes quit popup is open. Causes main.cpp to re-open it every frame so other persistent popups (e.g. import) cannot reassert themselves on top.

    // Multi-select state for visual layout editing
    bool visual_item_interacted_this_frame; // Set when any draggable item is hovered or active
    bool visual_select_rect_active; // True while drawing a selection rectangle
    ImVec2 visual_select_rect_start; // Screen coords where the selection rectangle started
    ManualPos *visual_deselect_candidate;
    // Item that was already selected when pressed; a plain click (no drag) on release deselects it
    ManualPos *visual_autopan_drag_pos;
    // Item being dragged this frame. Set while rendering, consumed by the edge auto-pan at the end
    // of the frame so the dragged group can follow the camera and stay under the mouse.

    // Keyboard-driven movement of the visual selection. The event handler accumulates the pixels a
    // hotkey asks for (key repeats included) and the layout editor applies and clears them while
    // rendering, where the selection and the camera are available.
    float pending_visual_move_x;
    float pending_visual_move_y;
    // Visibility hotkeys pressed on the map this frame. Consumed while the layout editor renders,
    // where the selection is known.
    bool visual_toggle_layout_hidden_pressed;
    bool visual_toggle_goal_hidden_pressed;
    bool visual_toggle_manual_pos_pressed;
    bool visual_delete_pressed;
    bool visual_copy_pressed;
    bool visual_select_all_pressed;
    // Save/apply/revert hotkeys, consumed by whichever window owns them. They are cleared at the
    // start of every event poll, so one that nobody picks up cannot fire a frame later.
    bool editor_save_pressed;
    bool editor_undo_pressed;
    bool editor_redo_pressed;
    bool settings_apply_pressed;
    bool settings_revert_pressed;
    // Template editor list navigation, consumed by the tab that is open.
    bool editor_next_goal_pressed;
    bool editor_prev_goal_pressed;
    // Frames left for a pending "Toggle Visual Layout Editor" hotkey press. The template editor owns
    // the button's conditions and side effects, so the request is handed to it; it opens itself first
    // if it was closed. The short lifetime bridges the frames a freshly opened editor needs to pick
    // its template back up, and drops the request when the conditions simply are not met.
    int toggle_visual_editing_request_ttl;


    char notes_buffer[65536]; // 64KB buffer to hold the text for the notes.
    char notes_path[MAX_PATH_LENGTH]; // The dynamic path to the current notes file.
    char search_buffer[256]; // Buffer for the search functionality.
    bool focus_search_box_requested; // Flag for Ctrl+F hotkey of tracker
    bool focus_tc_search_box; // CURRENTLY UNUSED Flag for Ctrl+F hotkey in the template creator
    int selected_coop_player_idx; // -1 = "All Players" (merged), 0..N-1 = individual player view
    int selected_coop_ghost_idx; // -1 = none; >=0 = a ghost (g_coop_ctx->ghost_players[idx]) is the selected view.
    // When >=0, selected_coop_player_idx is forced to -1; "All Players" = both -1.
    char selected_coop_ghost_uuid[48]; // UUID of the selected ghost (index is unstable across refreshes; match by UUID)
    int notes_widget_id_counter; // Used to force-reset the notes widget UI state

    // A count_from_stage stat stage captured or dropped a baseline this update, so the
    // stat_stage_baselines section of settings.json is out of date and tracker_update writes it back.
    bool stat_stage_baselines_dirty;

    // Host-side cache of serialized per-player and merged snapshots. Populated
    // during tracker_update_coop_merged so the player dropdown can switch views
    // without triggering a full disk reload (which would zero stale players
    // that haven't written their save files in the last 5 min).
    char *coop_player_snapshots[MAX_COOP_PLAYERS];
    size_t coop_player_snapshot_sizes[MAX_COOP_PLAYERS];
    // Parallel cache of ghost per-player snapshots (in ghost_players[] order), so
    // every broadcast path can re-send them alongside the roster snapshots without
    // re-reading disk. Receivers map a ghost to wire index (roster_count + ghost_idx).
    char *coop_ghost_snapshots[COOP_MAX_LOBBY];
    size_t coop_ghost_snapshot_sizes[COOP_MAX_LOBBY];
    int coop_ghost_snapshot_count;
    char *coop_merged_snapshot;
    size_t coop_merged_snapshot_size;
    int coop_view_dirty; // set when the dropdown changes; main loop re-applies the cached snapshot
    int coop_recv_resync_needed; // receiver: set after template reinit to force re-apply of cached recv snapshots

    // Per-view completion latch for coop. Without this, each merge cycle zeroes
    // run_completed/frozen_play_time_ticks (via coop_reset_template_progress) and
    // calculate_overall_progress immediately re-freezes to the current play time,
    // so the "frozen" timer keeps ticking. Slot 0 = All Players (merged),
    // slots 1..MAX_COOP_PLAYERS = individual player idx (0..N-1). Host runs
    // per-player updates every frame, so a single-slot cache wouldn't survive.
    bool coop_latched_run_completed[MAX_COOP_PLAYERS + 1];
    long long coop_latched_frozen_ticks[MAX_COOP_PLAYERS + 1];
    bool coop_latched_frozen_pending[MAX_COOP_PLAYERS + 1];

    // SpeedrunIGT stall detection. The mod's final_igt stops moving once ITS run is over, which
    // can happen before the tracked template counts as complete (a different category, for
    // example). When a game save arrives (the stats play time moved) without final_igt having
    // moved with it, the mod's timer is treated as stopped and the stats file takes over again -
    // including the freeze on completion - until record.json moves once more or the world changes.
    long long speedrunigt_last_ms; // final_igt as of the last comparison
    long long speedrunigt_last_save_ticks; // stats play time as of the last comparison
    bool speedrunigt_stalled; // true while the mod's timer is considered stopped
    // True once record.json reported "is_completed": true on a run the tracked template also
    // counts as complete. That final_igt IS the final time, so it is held from that moment on
    // instead of waiting for the next game save, and the stall detection above stops running.
    bool speedrunigt_final;

    // --- Fonts ---
    ImFont *roboto_font; // ImGui font for the settings window UI. Now loaded from ui_font_name.
    ImFont *tracker_font; // ImGui font for the main tracker grid display. Loaded from tracker_font_name.
    TTF_Font *minecraft_font; // SDL_TTF font for the overlay window.

    // --- Core Data ---
    TemplateData *template_data; // A pointer to the struct holding all parsed template and progress data.

    // --- File Paths ---
    char advancement_template_path[MAX_PATH_LENGTH]; // Full path to the current template .json file.
    char lang_path[MAX_PATH_LENGTH]; // Full path to the current language .json file.
    char layout_path[MAX_PATH_LENGTH]; // Full path to the current manual-layout .json file (may not exist).
    char saves_path[MAX_PATH_LENGTH]; // Path to the .minecraft/saves directory.
    char world_name[MAX_PATH_LENGTH]; // Name of the most recently played world.
    char advancements_path[MAX_PATH_LENGTH]; // Full path to the player's advancements .json file for the current world.
    char unlocks_path[MAX_PATH_LENGTH]; // Full path to the player's unlocks .json file (if applicable).
    char stats_path[MAX_PATH_LENGTH]; // Full path to the player's stats file (.json or .dat) for the current world.

    // Per-player legacy stat/achievement baselines. Replaces the old single-file snapshot
    // system — each coop player gets their own baseline so merged progress subtracts the
    // correct starting values. File-backed via {template_base}_{lowercase_username}_snapshot.json.
    // Type: std::unordered_map<std::string, PlayerLegacySnapshot>* (managed in tracker.cpp).
    void *legacy_player_snapshots;

    // Per-player zero points for stat stages set to "start counting when stage is reached".
    // Keyed "<uuid>|<goal_root>/<stage_id>", so a co-op stage subtracts the sum of the baselines of
    // the players contributing to it and each player counts from when they themselves reached it.
    // Solo tracking is the same store with one player in it.
    // Type: std::unordered_map<std::string, StatStageBaseline>* (managed in tracker.cpp).
    void *stat_stage_baselines;
    // Bumped once per co-op merge pass. An entry stamped with the current value belongs to a player
    // who contributed to this pass, which is how a stage sums only the players actually in the lobby.
    unsigned long long coop_merge_cycle;

    // Hermes live-update support
    HermesRotator hermes_rotator; // cipher tables, built once
    // Path to the restricted play.log.enc. Only the path is kept, never an open handle: on Windows an
    // open handle denies delete sharing, which would make Minecraft's "Delete World" fail on the world
    // Advancely is tracking. Every reader opens, reads and closes again (hermes_open_log).
    char hermes_log_path[MAX_PATH_LENGTH];
    long hermes_file_offset; // how far we've already read
    bool hermes_active; // true if Hermes was detected for this world
    char hermes_world_name[MAX_PATH_LENGTH]; // world play.log.enc was detected for
    bool hermes_wants_ipc_flush; // set when in-memory state changed; cleared by main loop after IPC write
    void *hermes_coop_stat_cache; // Per-player stat values for CUMULATIVE merge delta tracking
    // (std::unordered_map<std::string, int>*, managed in tracker.cpp)
    void *calc_player_store; // Co-op: each player's raw Calculated Stat ingredient values (CalcPlayerStore*)
    void *hermes_live_stats; // Local player's latest Hermes value per stat root name, for the editor's
    // Calculated Stat preview (std::unordered_map<std::string, double>*, managed in tracker.cpp)

    // Hermes replay disk-authority: last-modified time (unix ms) of the advancement/achievement
    // source file read during the most recent rebuild. The replay only re-applies an advancement
    // event whose Hermes timestamp is NEWER than this, so events the game has already persisted
    // (including /advancement revoke, which removes the entry) are left to the game files.
    uint64_t hermes_adv_file_mtime_ms; // Singleplayer / direct view: local player's adv file mtime
    void *hermes_adv_mtime_by_uuid; // Coop: per-player adv file mtime keyed by lowercase UUID
    // (std::unordered_map<std::string, uint64_t>*, managed in tracker.cpp)
};

/**
 * @brief Performs a case-insensitive check to see if a string contains another string.
 * Empty search querry matches everything
 * @param haystack The string to search within.
 * @param needle The string to search for.
 * @return True if the needle is found in the haystack, false otherwise.
 */
bool str_contains_insensitive(const char *haystack, const char *needle);


/**
 * @brief Calculates the overall progress percentage based on all tracked items. Advancements are separately!!
 * Advancements with is_recipe set to true count towards the progress here. (modern versions)
 *
 * It first calculates the total number of "steps" (e.g., Recipes, criteria, sub-stats or stat if no sub-stats, unlocks,
 * custom goals, and multi-stage goals),
 * then the number of completed "steps", and finally calculates the overall progress percentage.
 *
 * @param t A pointer to the Tracker struct.
 * @param version The version of the game.
 * @param settings A pointer to the AppSettings struct.
 *
 */
void tracker_calculate_overall_progress(Tracker *t, MC_Version version, const AppSettings *settings);

/**
 * @brief Determines whether a run counts as completed, honoring the template's own run
 * completion rule (TemplateData::run_completion): the required goal types and goals, plus the
 * optional count and overall progress percentage targets. With the default rule the run is only
 * complete at full 100% (advancements done and progress at 100%).
 *
 * This is the single source of truth for run completion; the latched
 * run_completed flag (frozen IGT, overlay "RUN COMPLETED" screen) derives from it.
 * Relies on the completion counts settled by tracker_calculate_overall_progress().
 *
 * @param td A pointer to the TemplateData with the current progress counts.
 * @return true if the run meets the active completion criteria.
 */
bool tracker_run_meets_completion(const TemplateData *td);

/**
 * @brief The "X/Y" counter the tracker title, info bar and overlay progress text show. This is the
 * template's run completion set (label from the lang file or derived from the checked types) when
 * the template has one, otherwise the plain advancement / achievement counter.
 * @return false when there is nothing to show (no rule and no advancements in the template).
 */
bool tracker_get_progress_counter(const TemplateData *td, MC_Version version, const char **label,
                                  int *done, int *total);

/**
 * @brief Whether the overall progress percentage belongs next to that counter. It spans the whole
 * template, so it is hidden while the template's run completion rule requires only a subset.
 */
bool tracker_progress_percent_shown(const TemplateData *td);

/**
 * @brief The name in front of the progress percentage. While the run completion rule requires only
 * the progress percentage, the percentage stands in for the counter, so the lang file's
 * "run_completion.label" names it; otherwise (or without a label) it is `fallback`.
 */
const char *tracker_progress_percent_label(const TemplateData *td, const char *fallback);

/**
 * @brief The counter label used when the language file has no "run_completion.label": the name of
 * the single type the required set spans (type_mask has one bit set, criteria and sub-stats included),
 * or "Goals" for a mix.
 * Shared with the template editor's preview so both agree.
 */
const char *run_completion_derived_label(int type_mask, bool modern);

/**
 * @brief Loads an SDL_Texture from a file and sets its scale mode.
 * @param renderer The SDL_Renderer to use.
 * @param path The path to the image file.
 * @param scale_mode The SDL_ScaleMode to apply (e.g., SDL_SCALEMODE_NEAREST).
 * @return A pointer to the created SDL_Texture, or nullptr on failure.
 */
SDL_Texture *load_texture_with_scale_mode(SDL_Renderer *renderer, const char *path, SDL_ScaleMode scale_mode);

// Shared goal-row widgets for selection combos (Compact overlay settings, editor Run Completion tab).
// The frame an animated icon is on right now, or the static texture when the goal has no .gif.
SDL_Texture *goal_icon_frame_texture(SDL_Texture *tex, const AnimatedTexture *anim);
// Height of one icon row, so a list clipper can skip rows without measuring them.
float goal_icon_row_height();
// A full-width selectable row with the goal's icon on the left and `text` to its right.
bool goal_icon_selectable(const char *id, const char *text, bool selected,
                          SDL_Texture *tex, const AnimatedTexture *anim);

/**
    * @brief Gets an SDL_Texture from a path, utilizing a specific cache to avoid redundant loads.
    * @param renderer The renderer to create the texture with.
    * @param cache A pointer to the cache array.
    * @param cache_count A pointer to the current number of items in the cache.
    * @param cache_capacity A pointer to the cache's current capacity.
    * @param path The path to the image file.
    * @param scale_mode The desired SDL_ScaleMode for the texture if it needs to be loaded.
    * @return A pointer to the cached or newly loaded SDL_Texture, or nullptr on failure.
*/
SDL_Texture *get_texture_from_cache(SDL_Renderer *renderer, TextureCacheEntry **cache, int *cache_count,
                                    int *cache_capacity, const char *path, SDL_ScaleMode scale_mode);


/**
 * @brief Frees all memory associated with an AnimatedTexture, including all its frame textures.
 *
 * Used within tracker_free_template_data(). Used for any .gif textures.
 *
 * @param anim The AnimatedTexture to be freed.
 */
void free_animated_texture(AnimatedTexture *anim);

/**
 * @brief Gets an AnimatedTexture from a path, utilizing a cache to avoid redundant loads.
 * @param renderer The SDL_Renderer to use for texture creation.
 * @param cache A pointer to the cache array.
 * @param cache_count A pointer to the current number of items in the cache.
 * @param cache_capacity A pointer to the cache's current capacity.
 * @param path The path to the GIF file.
 * @param scale_mode The desired SDL_ScaleMode for the texture frames if it needs to be loaded.
 * @return A pointer to the cached or newly loaded AnimatedTexture, or nullptr on failure.
 */
AnimatedTexture *get_animated_texture_from_cache(SDL_Renderer *renderer, AnimatedTextureCacheEntry **cache,
                                                 int *cache_count, int *cache_capacity, const char *path,
                                                 SDL_ScaleMode scale_mode);


/**
 * @brief Initializes a new Tracker instance.
 *
 * This function allocates memory for the Tracker struct, initializes SDL components for the overlay window,
 * initializes the minecraft font, loads the background textures, allocates memory for template data,
 * re-initializes the paths in the tracker struct, and loads and parses all game data (advancements, stats, etc.)
 * from the template and player save files.
 *
 * @param tracker A pointer to a Tracker struct pointer that will be allocated.
 * @param settings A pointer to the loaded application settings.
 * @return true if initialization was successful, false otherwise.
 */
bool tracker_new(Tracker **tracker, AppSettings *settings);

/**
 * @brief Handles SDL events specifically for the tracker window.
 *
 * It processes events like closing the window or keyboard inputs. For example,
 * pressing the ESCAPE key will toggle the visibility of the settings window.
 *
 * @param t A pointer to the Tracker struct.
 * @param event A pointer to the SDL_Event to process.
 * @param is_running A pointer to the main application loop's running flag.
 * @param settings_opened A pointer to the flag indicating if the settings window is open.
 */
void tracker_events(Tracker *t, SDL_Event *event, bool *is_running, bool *settings_opened);

/**
 * @brief Updates the state of the tracker.
 *
 * This function is responsible for the initial loading and parsing of all game data (advancements, stats, etc.)
 * from the template and player save files. It ensures this heavy operation is only performed once.
 * In the future, it could be used for animations or periodic data refreshing.
 *
 * @param t A pointer to the Tracker struct.
 * @param settings A pointer to the loaded application settings.
 */
void tracker_update(Tracker *t, const AppSettings *settings);

/**
 * @brief Renders the tracker window's contents.
 *
 * Currently UNUSED! -> tracker_render_gui()
 * This function clears the screen with the background color and will be responsible for drawing
 * all visual elements of the tracker, such as advancement icons, and so on.
 * Solely for non-ImGUI SDL rendering.
 *
 * @param t A pointer to the Tracker struct.
 * @param settings A pointer to the application settings containing color information.
 */
void tracker_render(Tracker *t, const AppSettings *settings);

/**
 * @brief Renders the tracker window's contents using ImGui.
 *
 * Using render_section_separator, srender_trackable_category_section, render_simple_item_section,
 * render_custom_goals_section and render_multi_stage_goals_section as helper functions it renders
 * the five main sections of the tracker window: advancements, stats, unlocks, custom goals and
 * multi-stage goals.
 *
 *
 * @param t Tracker struct
 * @param settings A pointer to the application settings containing color information
 */
void tracker_render_gui(Tracker *t, AppSettings *settings);

/**
 * @brief Lists the controls below the map (Search, View and everything in it, Settings, Notes) in the
 * settings search.
 *
 * @param t A pointer to the Tracker struct.
 * @param settings A pointer to the application settings, for the hotkeys named in the tooltips.
 */
void tracker_add_search_controls(const Tracker *t, const AppSettings *settings);

/**
 * @brief Reloads settings, frees all old template data, and loads a new template.
 *
 * This function is called at runtime when settings have changed to allow for
 * switching advancement templates, languages or background textures without
 * restarting the application.
 *
 * @param t A pointer to the Tracker struct.
 * @param settings A pointer to the application settings to use for re-initialization.
 */
void tracker_reinit_template(Tracker *t, AppSettings *settings);

/**
 * @brief Frees all cached per-player and merged coop snapshots on the Tracker.
 * Call whenever the snapshots would become misaligned with current state:
 * on template reinit (goal layout changed) and on coop roster changes
 * (slot N may now point to a different player).
 */
void tracker_clear_coop_snapshot_cache(Tracker *t);

/**
 * @brief Reloads settings and re-initializes all relevant paths in the tracker struct.
 *
 * This function is used to update the tracker's paths when the settings.json file
 * is changed at runtime, for example, to point to a new saves folder.
 * The function integrates Hermes Mod support.
 *
 * @param t A pointer to the Tracker struct.
 * @param settings A pointer to the application settings to use for path finding.
 */
void tracker_reinit_paths(Tracker *t, const AppSettings *settings);

/**
 * @brief (Re)opens the Hermes play.log.enc handle for the current world.
 *
 * Closes the existing handle and reopens it whenever the current world differs
 * from the one the handle was opened for, or when Hermes is enabled but no handle
 * is active yet (e.g. the file did not exist when the world first loaded). Safe to
 * call every save-driven update: it is a no-op when the handle already matches the
 * current world, so the read offset is preserved.
 *
 * @param t A pointer to the Tracker struct.
 * @param settings A pointer to the application settings.
 */
void tracker_refresh_hermes_log(Tracker *t, const AppSettings *settings);

/**
 * @brief The local player's latest Hermes value for a stat in the current world, newer than the
 * stats file until the game saves.
 * @param root_name The stat as a template spells it (e.g. "minecraft:custom/minecraft:jump").
 * @return false when Hermes reported nothing for that stat yet.
 */
bool tracker_hermes_live_stat(const Tracker *t, const char *root_name, double *value);

/**
 * @brief 1.6.4 and older: a player's value of a stat when the current world was loaded, which the
 * tracker subtracts so stats count per world.
 * @return 0 when there is no baseline for the player in the current world.
 */
int tracker_legacy_stat_baseline(const Tracker *t, const char *username, const char *root_name);

/**
 * @brief Loads and parses all data from template and language files.
 *
 * It reads the main template JSON to get the structure of advancements, stats, and unlocks.
 * If the template or language file does not exist, it will create empty skeleton files.
 * It also loads the corresponding language file for display names and then updates the progress
 * of each item by reading the player's actual save files.
 * For legacy versions it now only tries to read the snapshot file if the
 * StatsPerWorld Mod isn't used, otherwise it reads from the stats folder per-world.
 * This function now writes the stat_progress_override and custom_progress into the settings file.
 * Hotkeys are handled in settings_utils.cpp in the settings_save() function.
 * It also initializes the notes window through tracker_load_notes().
 *
 * @param t A pointer to the Tracker struct containing the necessary paths.
 * @param settings A pointer to the application settings.
 * @return true on success, false on a critical failure.
*/
bool tracker_load_and_parse_data(Tracker *t, AppSettings *settings);

/**
 * @brief Frees all resources associated with the Tracker instance.
 *
 * This includes destroying the SDL renderer (including cached textures and animations)
 * and window, and deallocating all dynamically
 * allocated memory for template data, including advancements, stats, unlocks,
 * (NOT custom, as that is saved in settings.json), multi-stage goals and their sub-items.
 * Also saves the state of the tracker map and lock state before freeing the tracker.
 *
 * @param tracker A pointer to the Tracker struct pointer to be freed.
 * @param settings A pointer to the application settings (modified to save view state of TrackerMap).
 */
void tracker_free(Tracker **tracker, AppSettings *settings);

/**
 * @brief Updates the tracker window's title with dynamic information.
 *
 * Constructs a detailed title string including world name, version, category,
 * progress, and playtime, then sets it as the window title.
 *
 * @param t A pointer to the Tracker struct containing the live data.
 * @param settings A pointer to the application settings.
 */
void tracker_update_title(Tracker *t, const AppSettings *settings);

/**
 * @brief Build the co-op "Syncing ..." label for the current dropdown selection.
 * Returns "Syncing with <Host>" when All Players is selected, or
 * "Syncing for <Username>" when a specific coop player is selected.
 * Writes nothing and returns false if the receiver is not connected.
 */
bool tracker_build_coop_sync_label(const Tracker *t, const AppSettings *settings,
                                   char *out, size_t out_size);

/**
 * @brief Loads the content of the template-specific notes file into the tracker's notes buffer.
 * If the file does not exist, the buffer is cleared.
 * @param t A pointer to the Tracker struct.
 * @param settings A pointer to the application settings containing the notes_path.
 */
void tracker_load_notes(Tracker *t, const AppSettings *settings);

/**
 * @brief Saves the current content of the tracker's notes buffer to the notes file.
 * @param t A pointer to the Tracker struct.
 * @param settings A pointer to the application settings containing the notes_path.
 */
void tracker_save_notes(const Tracker *t, const AppSettings *settings);

/**
 * @brief Prints the current advancement status to the console.
 *
 * This function is for debugging and prints progress on advancements, stats, unlocks,
 * custom goals and multi-stage goals. This function is only called when debug print
 * is turned on in the settings. It also logs everything to the log file if
 * print debug status is turned on in the settings.
 *
 * @param t A pointer to the Tracker struct.
 * @param settings A pointer to the application settings.
 */
void tracker_print_debug_status(Tracker *t, const AppSettings *settings);

/**
* @brief Polls the Hermes encrypted play.log.enc for new stat and advancement events.
*
* Called every frame. Reads only newly appended bytes since the last call.
*
* Both stat and advancement events are applied directly to in-memory state
* (fast path). The game files on disk are NOT read. When the game eventually
* saves, dmon fires a normal tracker_update() which re-reads from disk and
* corrects/confirms all in-memory values.
*
* Sets t->hermes_wants_ipc_flush when any in-memory state changes, so the
* overlay receives an IPC write this same frame.
*
* @param t        A pointer to the Tracker struct.
* @param settings A pointer to the application settings.
*/
void tracker_poll_hermes_log(Tracker *t, const AppSettings *settings);

/**
 * @brief Replay recent Hermes events after a disk-rebuild wiped in-memory state.
 *
 * The disk-rebuild path (tracker_update / tracker_update_coop_merged +
 * tracker_update_coop_single_player) runs when a manual goal toggle, stat
 * checkbox, or custom goal change sets g_needs_update. That rebuild reads
 * only the game files, which lag behind Hermes by up to one autosave interval
 * (~5 min in coop). This function re-applies Hermes events from the last
 * window_ms of the already-processed log segment so in-memory progress
 * reflects live Hermes data even immediately after a rebuild.
 *
 * The "time" field on each event (unix ms) is used as the window reference,
 * so paused / AFK sessions don't wrongly expire the window. The hermes file
 * offset is left untouched - forward polling resumes exactly where it was.
 *
 * @param t          Tracker.
 * @param settings   Application settings.
 * @param window_ms  Replay window in milliseconds, measured back from the newest
 *                   event. 0 (or less) replays every processed event.
 */
void tracker_hermes_replay_window(Tracker *t, const AppSettings *settings,
                                  long long window_ms);

/**
 * @brief Reads all co-op roster players' data files and merges into the tracker's TemplateData.
 *
 * Called by the Host instead of the normal tracker_update() path. Resets all progress,
 * iterates over each player in the roster, reads their game files by UUID, and merges
 * according to the per-goal-type merge settings (stat highest/cumulative, etc.).
 * Runs linked-goal iteration and progress calculation after merging.
 *
 * @param t        A pointer to the Tracker struct.
 * @param settings A pointer to the application settings (contains roster and merge settings).
 */
void tracker_update_coop_merged(Tracker *t, const AppSettings *settings);

/**
 * @brief Host-only: refresh the ghost-player roster from on-disk save files.
 *
 * Scans the world folder for player UUIDs not in the live roster and publishes
 * them to g_coop_ctx->ghost_players[]. Must run independently of client count
 * (ghosts exist precisely when nobody is connected), so it is called from the
 * regular host update path, not from tracker_update_coop_merged. No-op unless
 * network_mode == NETWORK_HOST and the coop_read_all_save_files toggle is on.
 */
void tracker_refresh_ghost_players(Tracker *t, const AppSettings *settings, MC_Version version);

/**
 * @brief Cancels and joins the background ghost-username resolver.
 *
 * Must be called before the co-op context is destroyed: the worker locks
 * g_coop_ctx->lobby_mutex after a blocking Mojang request, and a thread still
 * running when the process tears down faults on unloaded libraries. Waits out at
 * most the one request already in flight. Safe to call when no resolver is running.
 */
void tracker_shutdown_ghost_name_resolver(void);

/**
 * @brief Updates the tracker with a single player's progress (for individual player view in coop).
 * Same merge logic as tracker_update_coop_merged but only processes one player.
 */
void tracker_update_coop_single_player(Tracker *t, const AppSettings *settings, int player_idx);

/**
 * @brief Individual-player view for a ghost (a UUID not in the live roster).
 * Same single-player merge semantics as tracker_update_coop_single_player but
 * keyed directly by UUID/username instead of a roster index, and without the
 * per-slot completion latch. Used when a ghost is selected in the dropdown.
 */
void tracker_update_coop_single_player_by_uuid(Tracker *t, const AppSettings *settings,
                                               const char *uuid, const char *username);

/**
 * @brief Post-stamps the given UUID as the contributor on all completed
 * advancements and sub-stats with a non-zero value. Used by the singleplayer rebuild
 * path when the host is alone in a coop lobby, so contributor faces still
 * render in the All Players view.
 */
void tracker_stamp_solo_coop_contributor(Tracker *t, const char *uuid);

/**
 * @brief Applies a batch of custom goal/stat checkbox modifications from receivers.
 *
 * Called by the host after draining the custom mod queue. Modifies the template data
 * in-place and saves settings.
 *
 * @param t The tracker instance.
 * @param settings The current app settings (for save and merge mode checks).
 * @param mods Array of modification messages.
 * @param mod_count Number of modifications to apply.
 */
void tracker_apply_coop_mods(Tracker *t, const AppSettings *settings,
                             const CoopCustomGoalModMsg *mods, int mod_count);

/**
 * @brief Optimistically mutate the on-screen merged view (template_data) for a
 * single mod, without touching settings.json. Used on receivers to give
 * instant click/hotkey feedback before the host's broadcast comes back —
 * the receiver renders from network snapshots, so writing to local
 * settings.json (as tracker_apply_coop_mods does) doesn't change anything
 * visible. The host's eventual snapshot will overwrite this with the
 * authoritative state.
 */
void tracker_apply_mod_to_view(Tracker *t, const CoopCustomGoalModMsg *mod);

/**
 * @brief Receiver-side: register a goal as having a pending in-flight mod.
 *
 * After tracker_apply_mod_to_view, the receiver's optimistic state survives
 * only until the next host snapshot arrives (especially under Hermes activity
 * where snapshots are frequent). Until the host has actually processed the
 * mod and echoed it back, that snapshot reflects the *pre-mod* state, which
 * would visually revert the click.
 *
 * Calling this registers (parent_root, goal_root) as "skip me in merges" for
 * `ttl_ms` milliseconds. merge_coop_progress consults this list and leaves
 * matching items untouched. On the next snapshot after expiry, the host's
 * authoritative state wins.
 */
void tracker_pending_mod_register(const char *parent_root, const char *goal_root,
                                  uint32_t ttl_ms);

/**
 * @brief Receiver-side: should merge_coop_progress skip writing this item?
 *
 * Returns true if (parent_root, goal_root) has an unexpired pending mod.
 * `parent_root` may be empty for top-level items (custom goals, top-level stat
 * checkboxes); pass "" not nullptr.
 */
bool tracker_pending_mod_should_skip(const char *parent_root, const char *goal_root);

/**
 * @brief Host-side: enqueue host's own click/hotkey mod for batched persistence.
 *
 * Replaces direct tracker_apply_coop_mods calls in click sites — those rewrite
 * the entire settings.json on the UI thread, so spamming a counter stalls
 * frames. Instead, this just appends to an in-memory queue (cheap), and
 * main.cpp's existing receiver-mod batching path drains it alongside receiver
 * mods every 150ms.
 *
 * Caller must still call tracker_apply_mod_to_view for instant UI feedback,
 * since this function deliberately does not touch template_data.
 */
void tracker_queue_host_mod(const CoopCustomGoalModMsg *mod);

/**
 * @brief Host-side: drain queued host mods into `out`. Returns count drained.
 */
int tracker_drain_host_mods(CoopCustomGoalModMsg *out, int max_mods);

/**
 * @brief Recalculates overall progress percentage from current in-memory state.
 *
 * Called after a Hermes fast-path update so the overlay sees an up-to-date
 * percentage without a full disk re-read. Safe to call at any time.
 *
 * @param t        A pointer to the Tracker struct.
 * @param settings A pointer to the application settings.
 */
void tracker_recalculate_progress(Tracker *t, const AppSettings *settings);

// --- Visual Layout Editor -> Template Editor linked-goal hand-off ---
// Rebuilt every frame from the current visual selection (deduplicated, linkable goals only).
// The template editor reads these to append the visual selection as linked goals.
int tracker_get_visual_selected_goal_count(void);

const CounterLinkedGoal *tracker_get_visual_selected_goals(void);

// Requests the tracker to clear its visual selection on the next frame.
void tracker_request_clear_visual_selection(void);

// --- Visual Layout Editor selection <-> Template Editor undo history ---
// The map selection is part of what the editor's Undo takes back, so it has to be readable as
// something that outlives a template reload. These use the same stable element keys the tracker
// already keeps for that purpose (goal type, parent, root name and element, e.g. an
// advancement's Icon vs its Text).

/**
 * @brief Fills @p out with the stable key of every currently selected element, sorted.
 *
 * Sorted so two captures of the same selection compare equal. Only meaningful while the Visual
 * Layout Editor is running; comes back empty otherwise.
 */
void tracker_get_visual_selection_keys(std::vector<std::string> &out);

/**
 * @brief Selects exactly the elements carrying these keys, as soon as they exist on the map.
 *
 * An empty list is a real request to select nothing, which is how Undo gets back to a cleared
 * selection. The request survives a template reload triggered in the same breath (the reload's
 * own selection capture stands down for it), and keys with no element on the map are dropped.
 */
void tracker_restore_visual_selection_keys(const std::vector<std::string> &keys);

/**
 * @brief True while a selection is waiting to be matched to the map's elements.
 *
 * The editor's undo history uses this to hold off recording: during those frames the selection
 * is momentarily empty, which would otherwise be committed as a step of its own.
 */
bool tracker_visual_selection_is_settling(void);

// --- Visual Layout Editor -> Template Editor edit requests ---
// A hotkey pressed on the map can ask the template editor to change the selection, because the
// editor's copy of the template is the one that gets saved. The tracker only collects what was
// selected; the editor decides the new values from its own data and applies them.
typedef enum {
    VISUAL_EDIT_NONE = 0,
    VISUAL_EDIT_TOGGLE_LAYOUT_HIDDEN, // Per element: the manual layout "Hide" checkbox
    VISUAL_EDIT_TOGGLE_GOAL_HIDDEN, // Per goal: the "Hidden" checkbox (automatic layout + overlay)
    VISUAL_EDIT_TOGGLE_MANUAL_POS, // Per element: the Icon/Text/Progress manual positioning checkbox
    VISUAL_EDIT_DELETE, // Remove the selected goals and decorations from the template
    VISUAL_EDIT_COPY // Duplicate them, coordinates included, under a "_copy" id
} VisualEditRequest;

typedef struct {
    CounterLinkedGoal link; // Which goal the element belongs to
    char element[16]; // "Icon", "Text" or "Progress"; ignored by goal-level requests
    bool is_decoration; // True when link.root_name is a decoration id instead of a goal
} VisualEditItem;

/**
 * @brief The edit the visual selection is waiting for, or VISUAL_EDIT_NONE.
 */
VisualEditRequest tracker_get_visual_edit_request(void);

int tracker_get_visual_edit_item_count(void);

const VisualEditItem *tracker_get_visual_edit_items(void);

/**
 * @brief Marks the pending request as handled. Always call this once a request was read.
 */
void tracker_clear_visual_edit_request(void);

// --- Live template preview (Template Editor -> Tracker) ---
// While the Visual Layout Editor is open the editor can hand the tracker its unsaved template, so
// structural edits (copy, delete) show up on the map immediately instead of only after a save. The
// override replaces the three files the tracker would otherwise read; everything downstream of the
// parse is unchanged, which is what keeps the two copies of the template consistent.

/**
 * @brief Makes the tracker parse these JSON trees instead of the template/lang/layout files.
 *
 * Takes ownership of all three (lang and layout may be nullptr). Replaces any previous override.
 * The caller still has to trigger a reload for the change to take effect.
 */
void tracker_set_live_template_override(cJSON *template_json, cJSON *lang_json, cJSON *layout_json);

/**
 * @brief Drops the override so the next reload reads the files on disk again.
 */
void tracker_clear_live_template_override(void);

/**
 * @brief True while an override is set, i.e. the map may be showing unsaved template data.
 */
bool tracker_has_live_template_override(void);

/**
 * @brief Selects exactly these goals on the map as soon as they exist there.
 *
 * Used after a Copy, whose duplicates only appear once the map has reloaded. Every element of a
 * matched goal is selected (icon, text, progress, or all points of a decoration), so the `element`
 * field is ignored. Replaces the current selection; identities that never turn up are dropped.
 */
void tracker_request_visual_selection(const VisualEditItem *items, int count);

/**
 * @brief Looks up the position an element currently renders at, in template-editor coordinates.
 *
 * Used to seed a manual position with the element's current spot the moment the user enables it,
 * instead of dropping it at a fixed default. Reports false when the element is unknown or has not
 * rendered yet (culled or hidden), in which case the caller keeps its own default.
 *
 * @param section          "advancement", "stat", "unlock", "custom", "multi_stage" or "counter".
 * @param root_name        Root name of the goal, or of the criterion/sub-stat when parent_root_name is set.
 * @param parent_root_name Root name of the parent category for criteria/sub-stats, NULL otherwise.
 * @param element          "icon", "text" or "progress".
 * @param anchor           The anchor the returned coordinates should refer to.
 */
bool tracker_get_current_element_pos(Tracker *t, const char *section, const char *root_name,
                                     const char *parent_root_name, const char *element,
                                     AnchorPoint anchor, float *out_x, float *out_y);

/**
 * @brief Gives the manual-layout coordinates at the middle of what the tracker map currently shows.
 *
 * Derived from the camera offset and zoom, so it follows panning and zooming. Newly added goals and
 * decorations use it to land in view instead of at the map origin. Reports false when the tracker
 * or the window has no usable size yet.
 */
bool tracker_get_view_center_world(const Tracker *t, float *out_x, float *out_y);

#ifdef __cplusplus
} // extern "C"
#endif // __cplusplus

#endif //TRACKER_H
