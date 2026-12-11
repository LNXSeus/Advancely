// Copyright (c) 2026 LNXSeus. All Rights Reserved.
//
// This project is proprietary software. You are granted a license to use the software as-is.
// You may not copy, distribute, modify, reverse-engineer, maintain a fork, or use this software
// or its source code in any way without the express written permission of the copyright holder.
//
// Created by Linus on 24.06.2025.
//

#include <ctime>
#include "path_utils.h"

#ifdef __linux__
#include <pwd.h>
#endif

// TODO: Add this line to enable the update test
// Make update_temp folder in the same directory as the executable and put .zip file extracted in there
// This flag needs to be enabled ONLY on the version before the update
// #define MANUAL_UPDATE_TEST

// Temporarily disable specific warnings for the dmon.h library inclusion on Clang (macOS)
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#endif

extern "C" {
#define DMON_IMPL // Required for dmon
#include "dmon.h"
#include <cJSON.h>

#include "external/miniz.h"
}

// Restore the warnings
#ifdef __clang__
#pragma clang diagnostic pop
#endif

// SDL imports
#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <SDL3/SDL_messagebox.h> // For SDL_ShowMessageBox
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_atomic.h>
#include <SDL3/SDL_mutex.h>


// Local includes
#include "tracker.h" // includes main.h
#include "temp_creator.h"
#include "file_utils.h" // For fs_ensure_directory_exists when seeding the data directory
#include "overlay.h"
#include "settings.h"
#include "settings_preset_import.h" // For the --test-mode PRESET_KEY_LIST check
#include "global_event_handler.h"
#include "global_hotkeys.h" // For OS-level hotkey registration
#include "profiler.h" // For --profiler frame timing
#include "instance_poller.h" // For the background PATH_MODE_INSTANCE scan
#include "path_utils.h" // Include for find_player_data_files
#include "settings_utils.h" // Include for AppSettings and version checking
#include "logger.h"
#include "update_checker.h" // For update checker
#include "coop_net.h" // For co-op networking
#include "coop_net_relay.h" // For the --relay-test smoke test
#include "skin_cache.h" // For coop player face textures
#include "template_scanner.h" // For compute_template_goal_hash

// ImGUI imports
#include "imgui/imgui.h"
#include "imgui/imgui_internal.h" // For the Ctrl+Tab window-switcher configuration
#include "imgui/imgui_impl_sdl3.h"
#include "imgui/imgui_impl_sdlrenderer3.h"

// Platform specific includes
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h> // For ShellExecuteA (windows.h is included lean via dmon.h, so include explicitly)
#include <direct.h>
#define GetCurrentDir _getcwd
#else
#include <unistd.h> // For fork, execv, kill
#define GetCurrentDir getcwd
#include <sys/types.h> // For pid_t
#include <sys/wait.h> // For waitpid
#include <signal.h> // For SIGKILL
#include <fcntl.h>     // For O_* constants
#include <sys/mman.h>  // For shared memory
#include <sys/file.h>  // For flock (single-instance lock)
#include <semaphore.h> // For named semaphores (acting as mutexes)
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <libgen.h>
#endif

#if defined(__APPLE__) || defined(__linux__)
#include <sys/stat.h> // For mkdir/stat when seeding the writable user data directory
#include <dirent.h>   // For opendir/readdir when seeding the writable user data directory
#endif

SDL_AtomicInt g_needs_update;
SDL_AtomicInt g_settings_changed; // Watching when settings.json is modified to re-init paths
SDL_AtomicInt g_game_data_changed; // When game data is modified, custom counter is changed or manually override changed
SDL_AtomicInt g_apply_button_clicked;
SDL_AtomicInt g_templates_changed;
SDL_AtomicInt g_template_preview_changed;
SDL_AtomicInt g_settings_resync_from_app;
// Signal that an app-initiated change (e.g. Template Creator deleting the in-use template/language/layout)
// wrote straight into app_settings; the open Settings window should re-seed its editing buffers WITHOUT
// raising a spurious "unsaved changes" diff.
SDL_AtomicInt g_coop_broadcast_needed; // Custom goal change: broadcast + IPC without full file re-merge
SDL_AtomicInt g_hotkey_capture_armed;
SDL_AtomicInt g_hotkey_captured_scancode;
SDL_AtomicInt g_hotkey_captured_mods;
SDL_AtomicInt g_hotkey_captured_keycode;

// Change the global flag from a bool to our new enum.
ForceOpenReason g_force_open_reason = FORCE_OPEN_NONE;
char g_latest_known_version[64] = "";

// --- Command Line Globals for Linux packaging, --settings-file <path>, --disable-updater and --use-home-dir ---
static char g_custom_settings_path[MAX_PATH_LENGTH] = "";
static bool g_disable_updater = false;
static bool g_force_update_prompt = false; // --update: run the updater even when already up to date

#if defined(__linux__) // Linux only (--use-home-dir)
static bool g_use_home_dir = false;
#endif

static bool g_show_release_notes_on_startup = false;
// After auto-installing update it shows link to github release notes
static bool show_release_notes_window = false; // For rendering the release notes window
static bool show_welcome_window = false; // For rendering the welcome window on startup
static bool show_support_milestone_window = false; // For the one-time launch-milestone support ask
static char release_url_buffer[256] = {0};
static SDL_Texture *g_logo_texture = nullptr; // Loading the advancely logo

// Define the header structure globally so it can be used in both the full update and the continuous update blocks
typedef struct {
    char world_name[MAX_PATH_LENGTH];
    float time_since_last_update;
    // Top-bar labels the overlay used to read from its own settings copy (needed a
    // restart to refresh). Sent live here so template/version/category changes update
    // the overlay without restarting it. Sizes mirror the AppSettings fields.
    char version_str[64];
    char display_version_str[64];
    char category_display_name[MAX_PATH_LENGTH];
    // Co-op view state, pushed live so Compact mode can show contributor faces without a
    // restart (the overlay process has no g_coop_ctx of its own). coop_lobby_active mirrors
    // coop_net_get_state() != IDLE; coop_all_players_view is the merged view (no specific
    // player/ghost selected). coop_selected_uuid + coop_selected_offline pin one player's
    // face when a specific view is chosen. The roster lets the overlay resolve each stack
    // face's account type (offline -> Notch) exactly like the tracker does.
    bool coop_lobby_active;
    bool coop_all_players_view;
    char coop_selected_uuid[48];
    bool coop_selected_offline;
    int coop_lobby_count;

    struct {
        char uuid[48];
        bool is_offline;
    } coop_lobby[COOP_MAX_LOBBY];
} OverlayIPCHeader;

// Fill the version/category labels the overlay shows in its top bar. Sent live in the
// IPC header (alongside world_name/time) so a template/version/category change updates
// the overlay without restarting it. Call at every site that writes the header.
static void fill_overlay_ipc_labels(OverlayIPCHeader *header, const AppSettings *settings) {
    strncpy(header->version_str, settings->version_str, sizeof(header->version_str) - 1);
    header->version_str[sizeof(header->version_str) - 1] = '\0';
    strncpy(header->display_version_str, settings->display_version_str, sizeof(header->display_version_str) - 1);
    header->display_version_str[sizeof(header->display_version_str) - 1] = '\0';
    strncpy(header->category_display_name, settings->category_display_name, sizeof(header->category_display_name) - 1);
    header->category_display_name[sizeof(header->category_display_name) - 1] = '\0';
}

// Fill the co-op view state the Compact overlay needs to show contributor faces. Read live from
// g_coop_ctx (the overlay process has none), so a view switch or lobby change reflects without a
// restart. Call at every site that writes the IPC header, right after fill_overlay_ipc_labels.
static void fill_overlay_coop_state(OverlayIPCHeader *header, const Tracker *t, const AppSettings *settings) {
    header->coop_lobby_active = false;
    header->coop_all_players_view = false;
    header->coop_selected_uuid[0] = '\0';
    header->coop_selected_offline = false;
    header->coop_lobby_count = 0;

    bool lobby_active = g_coop_ctx && coop_net_get_state(g_coop_ctx) != COOP_NET_IDLE;
    header->coop_lobby_active = lobby_active;
    if (!lobby_active || !t || !settings) return;

    // Snapshot the lobby roster so the overlay can resolve each contributor face's account type
    // (offline accounts skip the Mojang fetch and fall back to Notch), matching the tracker.
    CoopLobbyPlayer lobby[COOP_MAX_LOBBY];
    int lc = coop_net_get_lobby_players(g_coop_ctx, lobby, COOP_MAX_LOBBY);
    if (lc > COOP_MAX_LOBBY) lc = COOP_MAX_LOBBY;
    header->coop_lobby_count = lc;
    for (int i = 0; i < lc; i++) {
        strncpy(header->coop_lobby[i].uuid, lobby[i].uuid, sizeof(header->coop_lobby[i].uuid) - 1);
        header->coop_lobby[i].uuid[sizeof(header->coop_lobby[i].uuid) - 1] = '\0';
        header->coop_lobby[i].is_offline = lobby[i].is_offline;
    }

    // Merged All-Players view vs a specific player/ghost selection (a ghost is a save-folder UUID
    // that may not be in the lobby, so its account type falls back to online, like the tracker).
    bool all_players = (t->selected_coop_player_idx == -1 && t->selected_coop_ghost_idx == -1);
    header->coop_all_players_view = all_players;
    if (!all_players) {
        const char *sel = nullptr;
        if (t->selected_coop_ghost_idx >= 0 && t->selected_coop_ghost_uuid[0] != '\0') {
            sel = t->selected_coop_ghost_uuid;
        } else {
            int idx = t->selected_coop_player_idx;
            if (idx >= 0 && idx < settings->coop_player_count) sel = settings->coop_players[idx].uuid;
        }
        if (sel && sel[0] != '\0') {
            strncpy(header->coop_selected_uuid, sel, sizeof(header->coop_selected_uuid) - 1);
            header->coop_selected_uuid[sizeof(header->coop_selected_uuid) - 1] = '\0';
            for (int i = 0; i < lc; i++) {
                if (strcmp(lobby[i].uuid, sel) == 0) {
                    header->coop_selected_offline = lobby[i].is_offline;
                    break;
                }
            }
        }
    }
}


// All builds now have the resources folder on the same level as the executable or .app bundle
static void find_and_set_resource_path(char *path_buffer, size_t buffer_size) {
    // For all builds (Windows, macOS, Linux and windows), find the executable's path.
    char exe_path[MAX_PATH_LENGTH];
    if (!get_executable_path(exe_path, sizeof(exe_path))) {
        strncpy(path_buffer, "resources", buffer_size - 1); // Fallback
        path_buffer[buffer_size - 1] = '\0';
        return;
    }

#if defined(__APPLE__)
    // On macOS, if running from a bundle, the resources folder is outside the .app directory.
    // The executable is at .../Advancely.app/Contents/MacOS/Advancely
    // The resources are at .../resources/ (a sibling of Advancely.app)
    // get_parent_directory strips one trailing component per level starting with the
    // executable filename, so reaching the .app's parent folder takes 4 levels:
    // Advancely -> MacOS -> Contents -> Advancely.app.
    if (strstr(exe_path, ".app/") != NULL) {
        char bundle_root_path[MAX_PATH_LENGTH];
        if (get_parent_directory(exe_path, bundle_root_path, sizeof(bundle_root_path), 4)) {
            snprintf(path_buffer, buffer_size, "%s/resources", bundle_root_path);
            if (path_exists(path_buffer)) {
                return; // Found it.
            }
        }
    }
#endif

    char exe_dir[MAX_PATH_LENGTH];
    // For Windows, Linux, and non-bundle macOS builds (don't exist), 'resources' is next to the executable.
    if (!get_parent_directory(exe_path, exe_dir, sizeof(exe_dir), 1)) {
        strncpy(path_buffer, "resources", buffer_size - 1);
        path_buffer[buffer_size - 1] = '\0';
        return;
    }

    snprintf(path_buffer, buffer_size, "%s/resources", exe_dir);
    if (path_exists(path_buffer)) {
        return; // Found it, we're done
    }

    // Ultimate fallback to a relative path if all else fails.
    strncpy(path_buffer, "resources", buffer_size - 1);
    path_buffer[buffer_size - 1] = '\0';
}


/**
 * @brief Serializes the TemplateData into a flat byte buffer.
 * This "flattens" the complex data structure so it can be sent to another process.
 */
size_t serialize_template_data(TemplateData *td, char *buffer) {
    if (!td || !buffer) return 0;

    char *head = buffer;

    // 1. Copy the main TemplateData struct.
    memcpy(head, td, sizeof(TemplateData));
    head += sizeof(TemplateData);

    // 2. Copy advancements and their criteria.
    for (int i = 0; i < td->advancement_count; i++) {
        memcpy(head, td->advancements[i], sizeof(TrackableCategory));
        head += sizeof(TrackableCategory);
        for (int j = 0; j < td->advancements[i]->criteria_count; j++) {
            memcpy(head, td->advancements[i]->criteria[j], sizeof(TrackableItem));
            head += sizeof(TrackableItem);
        }
    }

    // 3. Copy stats and their criteria.
    for (int i = 0; i < td->stat_count; i++) {
        memcpy(head, td->stats[i], sizeof(TrackableCategory));
        head += sizeof(TrackableCategory);
        for (int j = 0; j < td->stats[i]->criteria_count; j++) {
            memcpy(head, td->stats[i]->criteria[j], sizeof(TrackableItem));
            head += sizeof(TrackableItem);
        }
    }

    // 4. Copy multi-stage goals and their stages.
    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        memcpy(head, td->multi_stage_goals[i], sizeof(MultiStageGoal));
        head += sizeof(MultiStageGoal);
        for (int j = 0; j < td->multi_stage_goals[i]->stage_count; j++) {
            memcpy(head, td->multi_stage_goals[i]->stages[j], sizeof(SubGoal));
            head += sizeof(SubGoal);
        }
    }

    // 5. Copy unlocks.
    for (int i = 0; i < td->unlock_count; i++) {
        memcpy(head, td->unlocks[i], sizeof(TrackableItem));
        head += sizeof(TrackableItem);
    }

    // 6. Copy custom goals.
    for (int i = 0; i < td->custom_goal_count; i++) {
        memcpy(head, td->custom_goals[i], sizeof(TrackableItem));
        head += sizeof(TrackableItem);
    }

    // 7. Copy counter goals and their linked goals.
    for (int i = 0; i < td->counter_goal_count; i++) {
        memcpy(head, td->counter_goals[i], sizeof(CounterGoal));
        head += sizeof(CounterGoal);
        for (int j = 0; j < td->counter_goals[i]->linked_goal_count; j++) {
            memcpy(head, &td->counter_goals[i]->linked_goals[j], sizeof(CounterLinkedGoal));
            head += sizeof(CounterLinkedGoal);
        }
    }

    // 8. The overlay name pool the goals' overlay_name pointers point into. merge_coop_progress
    // stops reading before it, so co-op snapshots carry it along without using it.
    memcpy(head, &td->overlay_name_pool_size, sizeof(size_t));
    head += sizeof(size_t);
    if (td->overlay_name_pool_size > 0 && td->overlay_name_pool) {
        memcpy(head, td->overlay_name_pool, td->overlay_name_pool_size);
        head += td->overlay_name_pool_size;
    }

    return head - buffer; // Return the total size of the serialized data.
}


/**
 * @brief Deserializes a flat byte buffer back into a valid TemplateData structure.
 * This "rebuilds" the data in the overlay's memory space with new, valid pointers.
 */
static void deserialize_template_data(char *buffer, TemplateData *target_td) {
    if (!buffer || !target_td) return;

    char *head = buffer;

    // 1. Read the main TemplateData struct to get the counts.
    memcpy(target_td, head, sizeof(TemplateData));
    head += sizeof(TemplateData);

    // 2. Allocate memory for all the pointer arrays in the overlay's address space.
    target_td->advancements = (TrackableCategory **) calloc(target_td->advancement_count, sizeof(TrackableCategory *));
    target_td->stats = (TrackableCategory **) calloc(target_td->stat_count, sizeof(TrackableCategory *));
    target_td->multi_stage_goals = (MultiStageGoal **) calloc(target_td->multi_stage_goal_count,
                                                              sizeof(MultiStageGoal *));
    target_td->unlocks = (TrackableItem **) calloc(target_td->unlock_count, sizeof(TrackableItem *));
    target_td->custom_goals = (TrackableItem **) calloc(target_td->custom_goal_count, sizeof(TrackableItem *));
    target_td->counter_goals = (CounterGoal **) calloc(target_td->counter_goal_count, sizeof(CounterGoal *));

    // Decorations aren't serialized to the overlay; the memcpy above carried over the tracker's
    // dangling pointer and count, so clear them here to make a stray dereference impossible.
    target_td->decorations = nullptr;
    target_td->decoration_count = 0;
    // Same for the run completion rule's goal list; the overlay only needs the settled counts and label.
    target_td->run_completion.goal_refs = nullptr;
    target_td->run_completion.goal_ref_count = 0;
    // Still the tracker's address: kept to rebase the overlay_name pointers once the pool is read.
    const char *tracker_pool = target_td->overlay_name_pool;
    target_td->overlay_name_pool = nullptr;
    target_td->overlay_name_pool_size = 0;

    // 3. Read advancements and their criteria.
    for (int i = 0; i < target_td->advancement_count; i++) {
        target_td->advancements[i] = (TrackableCategory *) calloc(1, sizeof(TrackableCategory));
        memcpy(target_td->advancements[i], head, sizeof(TrackableCategory));
        head += sizeof(TrackableCategory);
        // linked_goals aren't serialized; drop the dangling tracker pointer/count carried by the memcpy.
        target_td->advancements[i]->linked_goals = nullptr;
        target_td->advancements[i]->linked_goal_count = 0;
        target_td->advancements[i]->criteria = (TrackableItem **) calloc(
            target_td->advancements[i]->criteria_count, sizeof(TrackableItem *));
        for (int j = 0; j < target_td->advancements[i]->criteria_count; j++) {
            target_td->advancements[i]->criteria[j] = (TrackableItem *) calloc(1, sizeof(TrackableItem));
            memcpy(target_td->advancements[i]->criteria[j], head, sizeof(TrackableItem));
            head += sizeof(TrackableItem);
        }
    }

    // 4. Read stats and their criteria.
    for (int i = 0; i < target_td->stat_count; i++) {
        target_td->stats[i] = (TrackableCategory *) calloc(1, sizeof(TrackableCategory));
        memcpy(target_td->stats[i], head, sizeof(TrackableCategory));
        head += sizeof(TrackableCategory);
        // linked_goals aren't serialized; drop the dangling tracker pointer/count carried by the memcpy.
        target_td->stats[i]->linked_goals = nullptr;
        target_td->stats[i]->linked_goal_count = 0;
        target_td->stats[i]->criteria = (TrackableItem **) calloc(target_td->stats[i]->criteria_count,
                                                                  sizeof(TrackableItem *));
        for (int j = 0; j < target_td->stats[i]->criteria_count; j++) {
            target_td->stats[i]->criteria[j] = (TrackableItem *) calloc(1, sizeof(TrackableItem));
            memcpy(target_td->stats[i]->criteria[j], head, sizeof(TrackableItem));
            head += sizeof(TrackableItem);
            target_td->stats[i]->criteria[j]->calc = nullptr;
        }
    }

    // 5. Read multi-stage goals and their stages.
    for (int i = 0; i < target_td->multi_stage_goal_count; i++) {
        target_td->multi_stage_goals[i] = (MultiStageGoal *) calloc(1, sizeof(MultiStageGoal));
        memcpy(target_td->multi_stage_goals[i], head, sizeof(MultiStageGoal));
        head += sizeof(MultiStageGoal);
        target_td->multi_stage_goals[i]->stages = (SubGoal **) calloc(target_td->multi_stage_goals[i]->stage_count,
                                                                      sizeof(SubGoal *));
        for (int j = 0; j < target_td->multi_stage_goals[i]->stage_count; j++) {
            target_td->multi_stage_goals[i]->stages[j] = (SubGoal *) calloc(1, sizeof(SubGoal));
            memcpy(target_td->multi_stage_goals[i]->stages[j], head, sizeof(SubGoal));
            head += sizeof(SubGoal);
            // linked_goals aren't serialized; drop the dangling tracker pointer/count carried by the memcpy.
            target_td->multi_stage_goals[i]->stages[j]->linked_goals = nullptr;
            target_td->multi_stage_goals[i]->stages[j]->linked_goal_count = 0;
        }
    }

    // 6. Read unlocks.
    for (int i = 0; i < target_td->unlock_count; i++) {
        target_td->unlocks[i] = (TrackableItem *) calloc(1, sizeof(TrackableItem));
        memcpy(target_td->unlocks[i], head, sizeof(TrackableItem));
        head += sizeof(TrackableItem);
    }

    // 7. Read custom goals.
    for (int i = 0; i < target_td->custom_goal_count; i++) {
        target_td->custom_goals[i] = (TrackableItem *) calloc(1, sizeof(TrackableItem));
        memcpy(target_td->custom_goals[i], head, sizeof(TrackableItem));
        head += sizeof(TrackableItem);
    }

    // 8. Read counter goals and their linked goals.
    for (int i = 0; i < target_td->counter_goal_count; i++) {
        target_td->counter_goals[i] = (CounterGoal *) calloc(1, sizeof(CounterGoal));
        memcpy(target_td->counter_goals[i], head, sizeof(CounterGoal));
        head += sizeof(CounterGoal);
        target_td->counter_goals[i]->linked_goals = (CounterLinkedGoal *) calloc(
            target_td->counter_goals[i]->linked_goal_count, sizeof(CounterLinkedGoal));
        for (int j = 0; j < target_td->counter_goals[i]->linked_goal_count; j++) {
            memcpy(&target_td->counter_goals[i]->linked_goals[j], head, sizeof(CounterLinkedGoal));
            head += sizeof(CounterLinkedGoal);
        }
    }

    // 9. The overlay name pool. Each goal's overlay_name still holds the tracker's address, which
    // becomes the same offset into this copy; anything outside the pool is dropped.
    size_t pool_size = 0;
    memcpy(&pool_size, head, sizeof(size_t));
    head += sizeof(size_t);
    if (pool_size > 0) {
        target_td->overlay_name_pool = (char *) malloc(pool_size);
        if (target_td->overlay_name_pool) {
            memcpy(target_td->overlay_name_pool, head, pool_size);
            target_td->overlay_name_pool[pool_size - 1] = '\0';
            target_td->overlay_name_pool_size = pool_size;
        }
    }
    auto rebase = [&](const char *&name) {
        if (!name) return;
        uintptr_t offset = (uintptr_t) name - (uintptr_t) tracker_pool;
        if (!target_td->overlay_name_pool || !tracker_pool || (uintptr_t) name < (uintptr_t) tracker_pool ||
            offset >= target_td->overlay_name_pool_size)
            name = nullptr;
        else
            name = target_td->overlay_name_pool + offset;
    };
    for (int i = 0; i < target_td->advancement_count; i++) {
        rebase(target_td->advancements[i]->overlay_name);
        for (int j = 0; j < target_td->advancements[i]->criteria_count; j++)
            rebase(target_td->advancements[i]->criteria[j]->overlay_name);
    }
    for (int i = 0; i < target_td->stat_count; i++) {
        rebase(target_td->stats[i]->overlay_name);
        for (int j = 0; j < target_td->stats[i]->criteria_count; j++)
            rebase(target_td->stats[i]->criteria[j]->overlay_name);
    }
    for (int i = 0; i < target_td->multi_stage_goal_count; i++) {
        rebase(target_td->multi_stage_goals[i]->overlay_name);
        for (int j = 0; j < target_td->multi_stage_goals[i]->stage_count; j++)
            rebase(target_td->multi_stage_goals[i]->stages[j]->overlay_name);
    }
    for (int i = 0; i < target_td->unlock_count; i++) rebase(target_td->unlocks[i]->overlay_name);
    for (int i = 0; i < target_td->custom_goal_count; i++) rebase(target_td->custom_goals[i]->overlay_name);
    for (int i = 0; i < target_td->counter_goal_count; i++) rebase(target_td->counter_goals[i]->overlay_name);
}


// Merges progress-only state from a serialize_template_data() buffer into an existing,
// already-loaded TemplateData. Unlike deserialize_template_data(), this preserves every
// pointer field (textures, criteria arrays, etc.) in the target, so it's safe to call
// inside the tracker process - the receiver merges host state without clobbering its
// own loaded resources. Returns true on success, false if counts don't match (indicating
// the receiver hasn't finished reloading to the host's template yet).
bool merge_coop_progress(const char *buffer, TemplateData *target) {
    if (!buffer || !target) return false;
    const char *head = buffer;

    TemplateData incoming;
    memcpy(&incoming, head, sizeof(TemplateData));
    head += sizeof(TemplateData);

    if (incoming.advancement_count != target->advancement_count ||
        incoming.stat_count != target->stat_count ||
        incoming.multi_stage_goal_count != target->multi_stage_goal_count ||
        incoming.unlock_count != target->unlock_count ||
        incoming.custom_goal_count != target->custom_goal_count ||
        incoming.counter_goal_count != target->counter_goal_count) {
        log_message(LOG_ERROR,
                    "[COOP] Merge skipped: template count mismatch with host "
                    "(host adv=%d stat=%d msg=%d unl=%d cg=%d cnt=%d, "
                    "receiver adv=%d stat=%d msg=%d unl=%d cg=%d cnt=%d). "
                    "Waiting for template sync to reload.\n",
                    incoming.advancement_count, incoming.stat_count, incoming.multi_stage_goal_count,
                    incoming.unlock_count, incoming.custom_goal_count, incoming.counter_goal_count,
                    target->advancement_count, target->stat_count, target->multi_stage_goal_count,
                    target->unlock_count, target->custom_goal_count, target->counter_goal_count);
        return false;
    }

    target->advancements_completed_count = incoming.advancements_completed_count;
    target->stats_completed_count = incoming.stats_completed_count;
    target->stats_completed_criteria_count = incoming.stats_completed_criteria_count;
    target->unlocks_completed_count = incoming.unlocks_completed_count;
    target->completed_criteria_count = incoming.completed_criteria_count;
    target->overall_progress_percentage = incoming.overall_progress_percentage;
    target->total_progress_steps = incoming.total_progress_steps;
    target->advancement_goal_count = incoming.advancement_goal_count;
    target->completion_goal_count = incoming.completion_goal_count;
    target->completion_goals_completed = incoming.completion_goals_completed;
    target->completion_type_mask = incoming.completion_type_mask;
    target->play_time_ticks = incoming.play_time_ticks;
    target->frozen_play_time_ticks = incoming.frozen_play_time_ticks;
    target->speedrunigt_ms = incoming.speedrunigt_ms;
    target->run_completed = incoming.run_completed;
    target->host_time_since_last_update = incoming.host_time_since_last_update;

    for (int i = 0; i < target->advancement_count; i++) {
        TrackableCategory in_cat;
        memcpy(&in_cat, head, sizeof(TrackableCategory));
        head += sizeof(TrackableCategory);

        TrackableCategory *dst = target->advancements[i];
        if (!dst || dst->criteria_count != in_cat.criteria_count) {
            log_message(LOG_ERROR, "[COOP] Merge skipped: criteria count mismatch for advancement %d.\n", i);
            return false;
        }
        dst->done = in_cat.done;
        dst->is_manually_completed = in_cat.is_manually_completed;
        dst->all_template_criteria_met = in_cat.all_template_criteria_met;
        dst->done_in_snapshot = in_cat.done_in_snapshot;
        dst->progress = in_cat.progress;
        dst->completed_criteria_count = in_cat.completed_criteria_count;
        memcpy(dst->first_contributor_uuid, in_cat.first_contributor_uuid,
               sizeof(dst->first_contributor_uuid));
        // Carry the per-advancement coop owner so the live-Hermes merge keeps
        // scoping an assigned complex advancement to its owner between game saves
        // (otherwise it regresses to "most criteria wins" until the next disk merge).
        memcpy(dst->assigned_owner_uuid, in_cat.assigned_owner_uuid,
               sizeof(dst->assigned_owner_uuid));

        for (int j = 0; j < in_cat.criteria_count; j++) {
            TrackableItem in_item;
            memcpy(&in_item, head, sizeof(TrackableItem));
            head += sizeof(TrackableItem);
            TrackableItem *dst_item = dst->criteria ? dst->criteria[j] : nullptr;
            if (!dst_item) continue;
            dst_item->done = in_item.done;
            dst_item->progress = in_item.progress;
            dst_item->initial_progress = in_item.initial_progress;
            dst_item->is_manually_completed = in_item.is_manually_completed;
        }
    }

    for (int i = 0; i < target->stat_count; i++) {
        TrackableCategory in_cat;
        memcpy(&in_cat, head, sizeof(TrackableCategory));
        head += sizeof(TrackableCategory);

        TrackableCategory *dst = target->stats[i];
        if (!dst || dst->criteria_count != in_cat.criteria_count) {
            log_message(LOG_ERROR, "[COOP] Merge skipped: criteria count mismatch for stat %d.\n", i);
            return false;
        }
        // Skip the top-level stat checkbox if the receiver has an in-flight
        // toggle for it — otherwise the host's pre-mod snapshot would briefly
        // revert the user's click before the host's echo arrives.
        bool skip_top = tracker_pending_mod_should_skip("", dst->root_name);
        if (!skip_top) {
            dst->done = in_cat.done;
            dst->is_manually_completed = in_cat.is_manually_completed;
            dst->all_template_criteria_met = in_cat.all_template_criteria_met;
            dst->done_in_snapshot = in_cat.done_in_snapshot;
            dst->progress = in_cat.progress;
            dst->completed_criteria_count = in_cat.completed_criteria_count;
            memcpy(dst->manual_completer_uuid, in_cat.manual_completer_uuid,
                   sizeof(dst->manual_completer_uuid));
        }

        for (int j = 0; j < in_cat.criteria_count; j++) {
            TrackableItem in_item;
            memcpy(&in_item, head, sizeof(TrackableItem));
            head += sizeof(TrackableItem);
            TrackableItem *dst_item = dst->criteria ? dst->criteria[j] : nullptr;
            if (!dst_item) continue;
            // Skip per-criterion if a pending mod targets it under this stat.
            if (tracker_pending_mod_should_skip(dst->root_name, dst_item->root_name)) continue;
            dst_item->done = in_item.done;
            dst_item->progress = in_item.progress;
            dst_item->initial_progress = in_item.initial_progress;
            dst_item->is_manually_completed = in_item.is_manually_completed;
            memcpy(dst_item->highest_contributor_uuid, in_item.highest_contributor_uuid,
                   sizeof(dst_item->highest_contributor_uuid));
            memcpy(dst_item->manual_completer_uuid, in_item.manual_completer_uuid,
                   sizeof(dst_item->manual_completer_uuid));
        }
    }

    for (int i = 0; i < target->multi_stage_goal_count; i++) {
        MultiStageGoal in_msg;
        memcpy(&in_msg, head, sizeof(MultiStageGoal));
        head += sizeof(MultiStageGoal);

        MultiStageGoal *dst = target->multi_stage_goals[i];
        if (!dst || dst->stage_count != in_msg.stage_count) {
            log_message(LOG_ERROR, "[COOP] Merge skipped: stage count mismatch for multi-stage goal %d.\n", i);
            return false;
        }
        dst->current_stage = in_msg.current_stage;

        for (int j = 0; j < in_msg.stage_count; j++) {
            SubGoal in_stage;
            memcpy(&in_stage, head, sizeof(SubGoal));
            head += sizeof(SubGoal);
            SubGoal *dst_stage = dst->stages ? dst->stages[j] : nullptr;
            if (!dst_stage) continue;
            dst_stage->current_stat_progress = in_stage.current_stat_progress;
            // Travels with the progress: it says whether that number is a real count-since-entry for
            // the player this snapshot belongs to, and the two are meaningless apart.
            dst_stage->stat_counting = in_stage.stat_counting;
            // Carry the stage's game-trigger state so a following recalculation re-derives the same
            // current_stage (the recompute reads game_trigger_met for non-stat stages) instead of regressing.
            dst_stage->coop_completed = in_stage.coop_completed;
            dst_stage->game_trigger_met = in_stage.game_trigger_met;
            dst_stage->satisfied = in_stage.satisfied;
        }
    }

    for (int i = 0; i < target->unlock_count; i++) {
        TrackableItem in_item;
        memcpy(&in_item, head, sizeof(TrackableItem));
        head += sizeof(TrackableItem);
        TrackableItem *dst_item = target->unlocks[i];
        if (!dst_item) continue;
        dst_item->done = in_item.done;
        dst_item->progress = in_item.progress;
        dst_item->initial_progress = in_item.initial_progress;
        dst_item->is_manually_completed = in_item.is_manually_completed;
    }

    for (int i = 0; i < target->custom_goal_count; i++) {
        TrackableItem in_item;
        memcpy(&in_item, head, sizeof(TrackableItem));
        head += sizeof(TrackableItem);
        TrackableItem *dst_item = target->custom_goals[i];
        if (!dst_item) continue;
        // Skip if the receiver has an in-flight click/increment on this goal.
        if (tracker_pending_mod_should_skip("", dst_item->root_name)) continue;
        dst_item->done = in_item.done;
        dst_item->progress = in_item.progress;
        dst_item->initial_progress = in_item.initial_progress;
        dst_item->is_manually_completed = in_item.is_manually_completed;
        memcpy(dst_item->custom_contributor_uuid, in_item.custom_contributor_uuid,
               sizeof(dst_item->custom_contributor_uuid));
        memcpy(dst_item->manual_completer_uuid, in_item.manual_completer_uuid,
               sizeof(dst_item->manual_completer_uuid));
    }

    for (int i = 0; i < target->counter_goal_count; i++) {
        CounterGoal in_cg;
        memcpy(&in_cg, head, sizeof(CounterGoal));
        head += sizeof(CounterGoal);

        CounterGoal *dst = target->counter_goals[i];
        if (!dst || dst->linked_goal_count != in_cg.linked_goal_count) {
            log_message(LOG_ERROR, "[COOP] Merge skipped: linked goal count mismatch for counter %d.\n", i);
            return false;
        }
        dst->completed_count = in_cg.completed_count;
        dst->done = in_cg.done;

        // Linked goals carry no dynamic state; skip over the wire bytes.
        head += (size_t) in_cg.linked_goal_count * sizeof(CounterLinkedGoal);
    }

    return true;
}


static void free_deserialized_data(TemplateData *td) {
    if (!td) return;

    if (td->advancements) {
        for (int i = 0; i < td->advancement_count; i++) {
            if (td->advancements[i]) {
                if (td->advancements[i]->criteria) {
                    for (int j = 0; j < td->advancements[i]->criteria_count; j++) {
                        free(td->advancements[i]->criteria[j]);
                    }
                    free(td->advancements[i]->criteria);
                }
                free(td->advancements[i]);
            }
        }
        free(td->advancements);
    }

    if (td->stats) {
        for (int i = 0; i < td->stat_count; i++) {
            if (td->stats[i]) {
                if (td->stats[i]->criteria) {
                    for (int j = 0; j < td->stats[i]->criteria_count; j++) {
                        free(td->stats[i]->criteria[j]);
                    }
                    free(td->stats[i]->criteria);
                }
                free(td->stats[i]);
            }
        }
        free(td->stats);
    }

    if (td->multi_stage_goals) {
        for (int i = 0; i < td->multi_stage_goal_count; i++) {
            if (td->multi_stage_goals[i]) {
                if (td->multi_stage_goals[i]->stages) {
                    for (int j = 0; j < td->multi_stage_goals[i]->stage_count; j++) {
                        free(td->multi_stage_goals[i]->stages[j]);
                    }
                    free(td->multi_stage_goals[i]->stages);
                }
                free(td->multi_stage_goals[i]);
            }
        }
        free(td->multi_stage_goals);
    }

    if (td->unlocks) {
        for (int i = 0; i < td->unlock_count; i++) {
            free(td->unlocks[i]);
        }
        free(td->unlocks);
    }

    if (td->custom_goals) {
        for (int i = 0; i < td->custom_goal_count; i++) {
            free(td->custom_goals[i]);
        }
        free(td->custom_goals);
    }

    if (td->counter_goals) {
        for (int i = 0; i < td->counter_goal_count; i++) {
            if (td->counter_goals[i]) {
                free(td->counter_goals[i]->linked_goals);
                free(td->counter_goals[i]);
            }
        }
        free(td->counter_goals);
    }
    free(td->overlay_name_pool);

    // Set pointers to nullptr after freeing to prevent double-freeing
    memset(td, 0, sizeof(TemplateData));
}

// ===================== TEMP DEBUG: overlay heap-corruption bisection =====================
// Walks every process heap (this is the same NT-heap validation whose failure fires the
// ntdll fast-fail we've been chasing, so it catches the corruption the CRT malloc/free heap
// suffers). Called at each stage of the overlay loop; logs exactly once, naming the FIRST
// stage in the whole run where a heap goes bad, which pins the culprit.
// Disabled since the crash stopped reproducing; reinstate this block and its call sites if it recurs.
#if 0
static void overlay_heapcheck(const char *stage) {
#ifdef _WIN32
    static bool reported = false;
    if (reported) return;
    HANDLE heaps[64];
    DWORD n = GetProcessHeaps(64, heaps);
    if (n > 64) n = 64;
    for (DWORD i = 0; i < n; i++) {
        if (!HeapValidate(heaps[i], 0, nullptr)) {
            reported = true;
            // OutputDebugString first: it goes straight to the debugger console and does NOT touch the
            // CRT heap/stdio, so it survives even if the corruption then crashes the fprintf log write.
            char msg[160];
            snprintf(msg, sizeof(msg), "[OVERLAY HEAPCHECK] Heap %p first detected CORRUPT at stage: %s\n",
                     heaps[i], stage);
            OutputDebugStringA(msg);
            log_message(LOG_ERROR, "%s", msg);
            return;
        }
    }
#else
    (void) stage;
#endif
}
#endif

// ========================================================================================


// A global helper to show a user-facing error pop-up
void show_error_message(const char *title, const char *message) {
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title, message, nullptr);
}


// LEGACY (<=1.6.4) ONLY. Receivers push their global stats .dat to the host so
// it can merge all players' progress. Mid-era and modern versions store data
// inside the shared save folder, which the host reads directly, so this path
// is skipped for those versions. Throttled to at most once per second unless
// `force` is true (used for dmon-driven change events).
static void receiver_maybe_upload_legacy_stats(const Tracker *tracker,
                                               const AppSettings *app_settings,
                                               bool force) {
    if (!tracker || !app_settings) return;
    if (app_settings->network_mode != NETWORK_RECEIVER) return;
    if (!g_coop_ctx || coop_net_get_state(g_coop_ctx) != COOP_NET_CONNECTED) return;

    MC_Version version = settings_get_version_from_string(app_settings->version_str);
    if (version > MC_VERSION_1_6_4) return; // Legacy-only path.

    static Uint64 s_last_upload_ms = 0;
    Uint64 now = SDL_GetTicks();
    if (!force && s_last_upload_ms != 0 && (now - s_last_upload_ms) < 1000) return;

    // Locate the receiver's own global stats .dat. SPW is ignored for receivers
    // (they always upload the global file); pass false to force global lookup.
    char world_name[MAX_PATH_LENGTH] = {};
    char adv_path[MAX_PATH_LENGTH] = {};
    char stats_path[MAX_PATH_LENGTH] = {};
    char unlocks_path[MAX_PATH_LENGTH] = {};
    find_player_data_files(
        tracker->saves_path, version, /*use_stats_per_world_mod*/ false,
        app_settings, world_name, adv_path, stats_path, unlocks_path, MAX_PATH_LENGTH
    );
    if (stats_path[0] == '\0') return;

    FILE *fp = fopen(stats_path, "rb");
    if (!fp) return;
    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsize <= 0 || fsize > 4 * 1024 * 1024) {
        fclose(fp);
        return;
    }
    void *bytes = malloc((size_t) fsize);
    if (!bytes) {
        fclose(fp);
        return;
    }
    size_t rd = fread(bytes, 1, (size_t) fsize, fp);
    fclose(fp);
    if (rd != (size_t) fsize) {
        free(bytes);
        return;
    }

    if (coop_net_send_legacy_stats_upload(g_coop_ctx,
                                          app_settings->local_player.uuid,
                                          world_name,
                                          bytes, (uint32_t) fsize)) {
        s_last_upload_ms = now;
    }
    free(bytes);
}

/**
 * @brief Callback function for dmon file watcher.
 * This function is called by dmon in a separate thread whenever a file event occurs.
 * It sets a global flag (g_needs_update) to true if a file is modified.
 * If the world path is fixed it will only signal an update if that world is modified.
 */
static void global_watch_callback(dmon_watch_id watch_id, dmon_action action, const char *rootdir, const char *filepath,
                                  const char *oldfilepath, void *user) {
    // Satisfying Werror - not used
    (void) watch_id;
    (void) rootdir;
    (void) oldfilepath;

    if (action == DMON_ACTION_MODIFY) {
        log_message(LOG_INFO, "[DEBUG - DMON - MAIN] Global Watcher triggered by file: %s\n", filepath);

        const char *ext = strrchr(filepath, '.');
        if (ext && ((strcmp(ext, ".json") == 0) || (strcmp(ext, ".dat") == 0))) {
            // In fixed world mode, only react to changes inside the locked world's folder.
            // filepath is relative to saves_path, e.g. "MyWorld/stats/uuid.json".
            // Ignore events from any other world folder.
            if (user) {
                const AppSettings *settings = (const AppSettings *) user;
                if (settings->path_mode == PATH_MODE_FIXED_WORLD &&
                    settings->fixed_world_path[0] != '\0') {
                    // Extract just the world name (last path component of fixed_world_path)
                    const char *world_name = strrchr(settings->fixed_world_path, '/');
                    if (!world_name) world_name = strrchr(settings->fixed_world_path, '\\');
                    world_name = world_name ? world_name + 1 : settings->fixed_world_path;

                    // Check that filepath starts with "WorldName/"
                    size_t name_len = strlen(world_name);
                    if (name_len == 0 ||
                        strncmp(filepath, world_name, name_len) != 0 ||
                        (filepath[name_len] != '/' && filepath[name_len] != '\\')) {
                        // This change is from a different world - ignore it entirely.
                        return;
                    }
                }
            }

            SDL_SetAtomicInt(&g_needs_update, 1);
            SDL_SetAtomicInt(&g_game_data_changed, 1);
        }
    }
}

/**
 * @brief Callback for dmon watching the CONFIG directory for settings.json.
 */
// Flag to suppress dmon settings watcher when the app itself writes to settings.json
// (e.g. checkbox toggles, hotkey counters). Prevents a destructive full reinit cycle.
SDL_AtomicInt g_suppress_settings_watch;

static void settings_watch_callback(dmon_watch_id watch_id, dmon_action action, const char *rootdir,
                                    const char *filepath, const char *oldfilepath, void *user) {
    (void) watch_id;
    (void) rootdir;
    (void) oldfilepath;
    (void) user;

    // AppSettings *settings = (AppSettings *) user;

    // Atomic settings saves (temp file + rename) land as DMON_ACTION_MOVE with the
    // new name, while in-place external edits land as DMON_ACTION_MODIFY. Treat both
    // the same so app-initiated saves stay suppressed and external edits still reload.
    if (action == DMON_ACTION_MODIFY || action == DMON_ACTION_MOVE) {
        // Only react to settings.json itself. Atomic saves also touch sibling
        // ".tmp.<pid>" and ".bak" files in this directory; ignore those quietly.
        if (strcmp(filepath, "settings.json") == 0) {
            log_message(LOG_INFO, "[DEBUG - DMON - MAIN] Settings Watcher triggered by file: %s\n", filepath);
            // If the app itself wrote settings.json (e.g. checkbox toggle, counter hotkey),
            // suppress the watcher to avoid a destructive full template reinit.
            if (SDL_SetAtomicInt(&g_suppress_settings_watch, 0) == 1) {
                log_message(LOG_INFO, "[DMON - MAIN] settings.json modified by app - suppressed.\n");
                return;
            }
            log_message(LOG_INFO, "[DMON - MAIN] settings.json modified. Triggering update.\n");

            SDL_SetAtomicInt(&g_settings_changed, 1);
        }
    }
}

// Renders the shared "please support Advancely" pitch: a short solo-dev note and a donate button.
static void render_support_pitch(float wrap_width) {
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap_width);
    ImGui::TextWrapped(
        "Advancely is a solo-dev project and it's just me (LNXS) building it, maintaining it for future Minecraft versions, "
        "answering your issues and implementing your suggestions.");
    ImGui::Spacing();
    ImGui::TextWrapped(
        "Advancely is free and it should stay so. The only real cost is the server used for coop, which is around $12 a year, "
        "and everything beyond that is purely my time.");
    ImGui::Spacing();
    ImGui::TextWrapped(
        "So one simple question: What is Advancely worth to you? If it helped you save time or made your runs more fun, "
        "a tip of any size genuinely keeps it going. Thank you!");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();

    if (support_advancely_button("Support Advancely!")) {
        SDL_OpenURL("https://streamlabs.com/lnxseus/tip");
    }
    if (ImGui::IsItemHovered()) {
        char support_tooltip[256];
        snprintf(support_tooltip, sizeof(support_tooltip),
                 "Opens streamlabs.com/lnxseus/tip in your browser.\n"
                 "Mention \"Advancely\" with your tip to get your name featured\n"
                 "in the Settings window and on the Overlay. Thank you!");
        ImGui::SetTooltip("%s", support_tooltip);
    }
}

// Renders a welcome message window with the advancely logo and a small tutorial on startup depending on setting
static void welcome_render_gui(bool *p_open, AppSettings *app_settings, Tracker *tracker, SDL_Texture *logo_texture) {
    if (!*p_open) {
        return;
    }

    // This flag tracks the state of the checkbox
    static bool dont_show_again = !app_settings->show_welcome_on_startup;

    ImGui::Begin("Welcome to Advancely!", p_open, ImGuiWindowFlags_AlwaysAutoResize);

    if (logo_texture) {
        float w, h;
        SDL_GetTextureSize(logo_texture, &w, &h);
        const float target_width = ADVANCELY_LOGO_SIZE;
        float aspect_ratio = h / w;
        ImVec2 new_size = ImVec2(target_width, target_width * aspect_ratio);
        ImGui::Image((ImTextureID) logo_texture, new_size);
        ImGui::Spacing();
    }

    ImGui::TextWrapped("Thank you for using Advancely!");
    ImGui::TextWrapped("A highly customizable and interactive tool to track your Minecraft progress.");
    ImGui::TextWrapped("If you have any issues/suggestions you can find more info on the");
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.6f, 1.0f, 1.0f));
    ImGui::Text("GitHub Page");
    ImGui::PopStyleColor();
    if (ImGui::IsItemClicked()) {
        SDL_OpenURL("https://github.com/LNXSeus/Advancely");
    }
    if (ImGui::IsItemHovered()) {
        char project_main_page_tooltip_buffer[1024];
        snprintf(project_main_page_tooltip_buffer, sizeof(project_main_page_tooltip_buffer),
                 "Opens the project's main page in your browser.");
        ImGui::SetTooltip("%s", project_main_page_tooltip_buffer);
    }
    ImGui::SameLine();
    ImGui::Text(".");
    ImGui::Separator();
    ImGui::Text("Getting Started:");
    ImGui::BulletText("Pan the View: Hold Right-Click or Middle-Click and drag.");
    ImGui::BulletText("Zoom: Use the Mouse Wheel.");
    ImGui::BulletText("Toggle Layout: Use the Manual Layout checkbox to switch between auto and manual layout.");
    ImGui::BulletText("Lock Layout: Press SPACE to prevent items from rearranging (automatic layout only).");
    ImGui::BulletText("Open Settings: Press ESC to configure everything.");
    ImGui::BulletText("A lot more info can be found when hovering over certain elements.");
    ImGui::Separator();

    render_support_pitch(460.0f);
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::Checkbox("Don't show this again", &dont_show_again);

    if (ImGui::Button("Close")) {
        *p_open = false;
    }

    // If the window was just closed (by button or 'X'), save the setting if it changed.
    if (!*p_open && (dont_show_again != !app_settings->show_welcome_on_startup)) {
        app_settings->show_welcome_on_startup = !dont_show_again;
        settings_save(app_settings, tracker->template_data, SAVE_CONTEXT_ALL);
    }

    ImGui::End();
}

// Renders the one-time support ask shown after a user has launched Advancely several times.
static void support_milestone_render_gui(bool *p_open, AppSettings *app_settings, Tracker *tracker,
                                         SDL_Texture *logo_texture) {
    if (!*p_open) {
        return;
    }

    ImGui::Begin("A small ask...", p_open, ImGuiWindowFlags_AlwaysAutoResize);

    if (logo_texture) {
        float w, h;
        SDL_GetTextureSize(logo_texture, &w, &h);
        const float target_width = ADVANCELY_LOGO_SIZE;
        float aspect_ratio = h / w;
        ImVec2 new_size = ImVec2(target_width, target_width * aspect_ratio);
        ImGui::Image((ImTextureID) logo_texture, new_size);
        ImGui::Spacing();
    }

    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 460.0f);
    ImGui::TextWrapped(
        "You've opened Advancely quite a few times now, and that honestly means a lot to me.");
    ImGui::PopTextWrapPos();
    ImGui::Separator();
    ImGui::Spacing();

    render_support_pitch(460.0f);
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (ImGui::Button("Maybe later")) {
        *p_open = false;
    }

    if (!*p_open && !app_settings->support_prompt_shown) {
        app_settings->support_prompt_shown = true;
        settings_save(app_settings, tracker->template_data, SAVE_CONTEXT_ALL);
    }

    ImGui::End();
}


/**
 * @brief Checks if a window rect (from saved settings) is visible on any current display.
 * Returns false if the window is entirely off-screen, meaning its position needs resetting.
 */
static bool is_window_on_screen(int x, int y, int w, int h) {
    // Default/unset positions - SDL will center these itself, always fine.
    if (x == DEFAULT_WINDOW_POS || y == DEFAULT_WINDOW_POS) return true;
    // Use a minimum visible area: at least 64x32 px of the title bar must be on-screen.
    const int MIN_VISIBLE_W = 64;
    const int MIN_VISIBLE_H = 32;
    SDL_Rect window_rect = {x, y, (w > 0 ? w : MIN_VISIBLE_W), (h > 0 ? h : MIN_VISIBLE_H)};

    int display_count = 0;
    SDL_DisplayID *displays = SDL_GetDisplays(&display_count);
    if (!displays || display_count == 0) return true; // Can't check - assume fine.

    bool visible = false;
    for (int i = 0; i < display_count; i++) {
        SDL_Rect bounds;
        if (SDL_GetDisplayBounds(displays[i], &bounds)) {
            // Check if at least MIN_VISIBLE_W x MIN_VISIBLE_H pixels of the top-left area overlap.
            SDL_Rect check = {window_rect.x, window_rect.y, MIN_VISIBLE_W, MIN_VISIBLE_H};
            SDL_Rect intersection;
            if (SDL_GetRectIntersection(&check, &bounds, &intersection)) {
                visible = true;
                break;
            }
        }
    }
    SDL_free(displays);
    return visible;
}

// ------------------------------------ END OF STATIC FUNCTIONS ------------------------------------


// ACCESSOR FUNCTIONS

// For some files we wan't to check if we need the Application directory or the users home directory.
const char *get_resources_path() {
#if defined(__linux__)
    if (g_use_home_dir) {
        static char path[MAX_PATH_LENGTH] = "";
        if (path[0] == '\0') {
            const char *homedir;

            if ((homedir = getenv("HOME")) == NULL) {
                homedir = getpwuid(getuid())->pw_dir;
            }
            snprintf(path, sizeof(path), "%s/.local/share/advancely", homedir);
        }
        return path;
    }
#elif defined(__APPLE__)
    // macOS denies write access to anything shipped alongside the .app bundle (read-only DMGs,
    // App Translocation, restrictive extract permissions), so all user-writable data lives in
    // ~/Library/Application Support/Advancely. Only icons/ and the app's own logo keep loading from
    // the bundle via get_application_dir() (never written to, and 111 MB not worth duplicating);
    // seed_macos_support_dir() populates this location on first run.
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        const char *homedir = getenv("HOME");
        if (homedir == NULL || homedir[0] == '\0') {
            // Without HOME we cannot resolve Application Support; fall back to the bundle directory.
            return get_application_dir();
        }
        snprintf(path, sizeof(path), "%s/Library/Application Support/Advancely", homedir);
    }
    return path;
#endif

    return get_application_dir();
}

const char *get_cert_bundle_path() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        snprintf(path, sizeof(path), "%s/ca_certificates/cacert.pem", get_resources_path());
    }
    return path;
}

// For Application files we want to get the Application directory.
const char *get_application_dir() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        // This runs only ONCE, the very first time this function is called.
        find_and_set_resource_path(path, sizeof(path));
    }
    return path;
}

// Base directory holding the goal icons, WITHOUT a trailing slash.
//
// Icons live in the writable data directory so that importing a template can extract its icons and
// so the icon picker shows shipped and imported icons in one listing. If that directory is missing
// (seeding has not run or failed) this falls back to the shipped copy, which always exists, so a bad
// seed degrades to "cannot import new icons" instead of "no icons render at all".
//
// Resolved once per process: seeding happens at startup long before any icon loads, and a single
// cached check keeps this off the hot path of loading thousands of individual icons.
const char *get_icons_base_path() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        snprintf(path, sizeof(path), "%s/icons", get_resources_path());
        if (!path_exists(path)) {
            snprintf(path, sizeof(path), "%s/icons", get_application_dir());
        }
    }
    return path;
}

const char *get_settings_file_path() {
    // Check for custom path from CLI first
    if (g_custom_settings_path[0] != '\0') {
        return g_custom_settings_path;
    }
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        // It calls the function above to get the base path and builds its own path.
        snprintf(path, sizeof(path), "%s/config/settings.json", get_resources_path());
    }
    return path;
}

const char *get_notes_dir_path() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        snprintf(path, sizeof(path), "%s/notes", get_resources_path());
    }
    return path;
}

const char *get_notes_manifest_path() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        // This one cleverly builds on another accessor function.
        snprintf(path, sizeof(path), "%s/manifest.json", get_notes_dir_path());
    }
    return path;
}

// Friendly base directory shown to users for the writable data folders. This is the display
// counterpart to get_resources_path() (which returns the real absolute path): it uses the short
// "~"-style form and reflects the Linux --use-home-dir choice at runtime. Safe to cache because the
// flag is parsed at startup, long before any tooltip renders.
static const char *get_data_dir_display_base() {
#if defined(__APPLE__)
    return "~/Library/Application Support/Advancely";
#elif defined(__linux__)
    return g_use_home_dir ? "~/.local/share/advancely" : "resources";
#else
    return "resources";
#endif
}

const char *get_config_display_path() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        snprintf(path, sizeof(path), "%s/config", get_data_dir_display_base());
    }
    return path;
}

const char *get_templates_display_path() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        snprintf(path, sizeof(path), "%s/templates", get_data_dir_display_base());
    }
    return path;
}

const char *get_icons_display_path() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        snprintf(path, sizeof(path), "%s/icons", get_data_dir_display_base());
    }
    return path;
}

const char *get_fonts_display_path() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        snprintf(path, sizeof(path), "%s/fonts", get_data_dir_display_base());
    }
    return path;
}

const char *get_gui_display_path() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        snprintf(path, sizeof(path), "%s/gui", get_data_dir_display_base());
    }
    return path;
}

const char *get_reference_files_display_path() {
    static char path[MAX_PATH_LENGTH] = "";
    if (path[0] == '\0') {
        snprintf(path, sizeof(path), "%s/reference_files", get_data_dir_display_base());
    }
    return path;
}

const char *get_logs_display_path() {
#if defined(__APPLE__) || defined(__linux__)
    if (strcmp(get_resources_path(), get_application_dir()) != 0) return get_data_dir_display_base();
#endif
    return "";
}

void get_logs_dir_path(char *out, size_t out_size) {
    if (strcmp(get_resources_path(), get_application_dir()) != 0) {
        snprintf(out, out_size, "%s", get_resources_path());
    } else if (GetCurrentDir(out, out_size) == nullptr) {
        snprintf(out, out_size, ".");
    }
}

void get_loose_file_path(const char *file_name, char *out, size_t out_size) {
    const char *data = get_resources_path();
    if (strcmp(data, get_application_dir()) == 0) {
        snprintf(out, out_size, "%s", file_name);
        return;
    }
    fs_ensure_directory_exists(data);
    snprintf(out, out_size, "%s/%s", data, file_name);
}

// Builds the argument list for (re)launching the overlay child process, propagating the runtime
// flags this process was started with. This is critical: the overlay resolves its data directory
// from get_resources_path(), which on Linux depends on --use-home-dir, and its settings file from
// get_settings_file_path(), which depends on --settings-file. Without propagation the overlay reads
// a different location than the tracker. On the Linux packages (.deb/.rpm/AUR) the launcher passes
// --use-home-dir to the tracker, so an overlay spawned without it reads the read-only /usr/share
// copy of settings.json and never sees the user's changes (and fails to write its skin cache there).
#ifdef _WIN32
static void build_overlay_command_line(char *out, size_t out_size, const char *exe_path) {
    snprintf(out, out_size, "\"%s\" --overlay", exe_path);
    if (g_custom_settings_path[0] != '\0') {
        size_t len = strlen(out);
        if (len < out_size) {
            snprintf(out + len, out_size - len, " --settings-file \"%s\"", g_custom_settings_path);
        }
    }
}
#else
// Fills argv (capacity must be >= 6, including the nullptr terminator).
static void build_overlay_argv(char *exe_path, char *argv[]) {
    int n = 0;
    argv[n++] = exe_path;
    argv[n++] = (char *) "--overlay";
#ifdef __linux__
    if (g_use_home_dir) argv[n++] = (char *) "--use-home-dir";
#endif
    if (g_custom_settings_path[0] != '\0') {
        argv[n++] = (char *) "--settings-file";
        argv[n++] = g_custom_settings_path;
    }
    argv[n] = nullptr;
}
#endif

// Launches the overlay child process and records its handle/pid on the tracker.
static bool spawn_overlay_process(Tracker *t) {
    char exe_path[MAX_PATH_LENGTH];
    if (!get_executable_path(exe_path, sizeof(exe_path))) {
        log_message(LOG_ERROR, "[MAIN] Could not resolve the executable path. Overlay not started.\n");
        return false;
    }
#ifdef _WIN32
    STARTUPINFOA si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    char args[MAX_PATH_LENGTH * 2 + 64];
    build_overlay_command_line(args, sizeof(args), exe_path);

    if (CreateProcessA(nullptr, args, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si,
                       &t->overlay_process_info)) {
        log_message(LOG_INFO, "[MAIN] Overlay process started with PID: %lu\n",
                    t->overlay_process_info.dwProcessId);
        return true;
    }
    log_message(LOG_ERROR, "[MAIN] Failed to create overlay process. Error code: %lu\n", GetLastError());
    return false;
#else
    pid_t pid = fork();
    if (pid == 0) {
        // Child process
        char *args[6];
        build_overlay_argv(exe_path, args);
        execv(exe_path, args);
        log_message(LOG_ERROR, "[MAIN] Child process execv failed.\n");
        _exit(1); // Should not be reached
    }
    if (pid > 0) {
        t->overlay_pid = pid;
        log_message(LOG_INFO, "[MAIN] Overlay process started with PID: %d\n", pid);
        return true;
    }
    log_message(LOG_ERROR, "[MAIN] Failed to fork overlay process.\n");
    return false;
#endif
}

// Prints a message into the terminal that launched this process. On Windows Advancely is built for
// the GUI subsystem and therefore has no console of its own, so attach to the parent one (the
// cmd/PowerShell window that ran "Advancely --overlay") and print there. If there is no console to
// attach to, e.g. when the overlay was spawned by the tracker or launched from Explorer, nothing is
// printed and the log file remains the record.
static void print_console_error(const char *msg) {
#ifdef _WIN32
    static bool console_attached = false;
    if (!console_attached) {
        if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
#ifdef _MSC_VER
        FILE *reopened = nullptr;
        freopen_s(&reopened, "CONOUT$", "w", stderr);
#else
        (void) freopen("CONOUT$", "w", stderr);
#endif
        console_attached = true;
    }
#endif
    fprintf(stderr, "%s", msg);
    fflush(stderr);
}

// How long the tracker waits for the overlay process to shut down on its own before killing it.
// Purely a backstop against an overlay that has stopped responding: the normal path is driven by
// the process actually exiting, so this timeout is not reached during a healthy restart.
#define OVERLAY_SHUTDOWN_TIMEOUT_MS 5000

// How long a starting overlay keeps retrying the single-overlay guard before giving up. The OS
// releases the guard as part of tearing the previous overlay process down, and that teardown is not
// finished at the instant the tracker can already read the process's exit code, so a replacement
// spawned right away can find the name still taken for a few milliseconds. Retrying rides that
// window out instead of exiting as a bogus duplicate; a real second overlay still exits, just this
// much later.
#define OVERLAY_INSTANCE_LOCK_WAIT_MS 2000
#define OVERLAY_INSTANCE_LOCK_POLL_MS 25

// --- Overlay instance guard -------------------------------------------------------------------
// Mirrors the tracker's single-instance guard further down, but for the overlay window. The
// overlay process takes the guard at startup and the OS drops it when that process dies, so the
// tracker can always tell whether an overlay is on screen, including one the user started by hand
// with --overlay (the Waywall setup). See OVERLAY_INSTANCE_MUTEX_NAME in ipc_data.h.
#ifdef _WIN32
static HANDLE g_overlay_instance_mutex = nullptr;
#else
static int g_overlay_instance_fd = -1;

// The lock lives next to the settings file (not the CWD) so it follows --settings-file and
// --use-home-dir, exactly like the tracker's single-instance lock.
static void get_overlay_instance_lock_path(char *out, size_t out_size) {
    snprintf(out, out_size, "%s.overlay.lock", get_settings_file_path());
}
#endif

// Called by the overlay process at startup. Returns false when another overlay still holds the
// guard after OVERLAY_INSTANCE_LOCK_WAIT_MS, which means this one must not open a second window. A
// guard that cannot be created at all never blocks the overlay: it returns true and the old
// behaviour applies.
static bool overlay_instance_lock_acquire(void) {
    const Uint64 deadline = SDL_GetTicks() + OVERLAY_INSTANCE_LOCK_WAIT_MS;
    bool waited = false;
#ifdef _WIN32
    for (;;) {
        HANDLE h = CreateMutexA(nullptr, TRUE, OVERLAY_INSTANCE_MUTEX_NAME);
        if (h == nullptr) {
            log_message(LOG_ERROR, "[OVERLAY PROCESS] Failed to create the overlay instance guard. Error: %lu\n",
                        GetLastError());
            return true;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            // Handle intentionally left open for the process lifetime; the OS releases it on exit.
            g_overlay_instance_mutex = h;
            if (waited) {
                log_message(LOG_INFO, "[OVERLAY PROCESS] Took the overlay instance guard once the previous "
                            "overlay process had finished exiting.\n");
            }
            return true;
        }
        CloseHandle(h);
        if (SDL_GetTicks() >= deadline) return false;
        waited = true;
        SDL_Delay(OVERLAY_INSTANCE_LOCK_POLL_MS);
    }
#else
    char lock_path[1088];
    get_overlay_instance_lock_path(lock_path, sizeof(lock_path));
    int fd = open(lock_path, O_CREAT | O_RDWR, 0644);
    if (fd < 0) {
        log_message(LOG_ERROR, "[OVERLAY PROCESS] Failed to open the overlay instance guard '%s'.\n", lock_path);
        return true;
    }
    for (;;) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            // fd intentionally left open to hold the flock for the process lifetime.
            g_overlay_instance_fd = fd;
            if (waited) {
                log_message(LOG_INFO, "[OVERLAY PROCESS] Took the overlay instance guard once the previous "
                            "overlay process had finished exiting.\n");
            }
            return true;
        }
        if (SDL_GetTicks() >= deadline) {
            close(fd);
            return false;
        }
        waited = true;
        SDL_Delay(OVERLAY_INSTANCE_LOCK_POLL_MS);
    }
#endif
}

// Called by the tracker. True when SOME overlay process is alive, whether it is this tracker's own
// child or one the user launched separately.
static bool overlay_instance_is_held(void) {
#ifdef _WIN32
    HANDLE h = OpenMutexA(SYNCHRONIZE, FALSE, OVERLAY_INSTANCE_MUTEX_NAME);
    if (h != nullptr) {
        CloseHandle(h);
        return true;
    }
    return false;
#else
    char lock_path[1088];
    get_overlay_instance_lock_path(lock_path, sizeof(lock_path));
    int fd = open(lock_path, O_RDWR);
    if (fd < 0) return false; // No overlay has ever run for this settings file.
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return true;
    }
    // flock locks are per open file description, so releasing this probe fd leaves any other
    // process's lock untouched.
    flock(fd, LOCK_UN);
    close(fd);
    return false;
#endif
}

// True when this tracker spawned the overlay itself and that child is still alive.
static bool tracker_owns_overlay_process(const Tracker *t) {
#ifdef _WIN32
    return t != nullptr && t->overlay_process_info.hProcess != nullptr;
#else
    return t != nullptr && t->overlay_pid > 0;
#endif
}

// True when an overlay is on screen that this tracker did NOT start, i.e. one launched with
// --overlay. The tracker can neither restart nor close it, so it must leave it alone and tell the
// user to do it by hand.
static bool external_overlay_attached(const Tracker *t) {
    return !tracker_owns_overlay_process(t) && overlay_instance_is_held();
}

#if defined(__APPLE__) || defined(__linux__)
// Name of the stamp file written into the data directory after a fully successful seed. It holds
// the ADVANCELY_VERSION string it was written for; when that matches the running build the entire
// recursive walk is skipped. Dot-prefixed so it stays out of the way in a folder users browse.
#define SEED_STAMP_FILENAME ".seed_version"

// How a seeded subdirectory treats files that already exist at the destination.
typedef enum {
    SEED_PRESERVE, // Never overwrite. For anything the user owns or imports.
    SEED_REFRESH,  // Overwrite with the shipped copy. For files the app owns and updates.
    SEED_REFRESH_KEEP_SETTINGS // SEED_REFRESH, except an existing settings.json is never overwritten.
} SeedPolicy;

// Recursively copies src into dst. Under SEED_PRESERVE only files MISSING at the destination are
// copied, so the user's settings, custom templates and imports are never overwritten. Under
// SEED_REFRESH the shipped copy wins, which is how updated default templates and a refreshed cert
// bundle reach users. Either way this only runs when the version stamp does not match, so a
// SEED_REFRESH directory is rewritten once per version, not on every launch.
//
// Returns false if anything could not be copied, so the caller can withhold the stamp and retry on
// the next launch. A source that does not exist is NOT a failure: there is simply nothing to copy,
// and retrying forever would never fix it.
static bool seed_copy_recursive(const char *src, const char *dst, SeedPolicy policy) {
    struct stat st;
    if (stat(src, &st) != 0) return true; // Nothing to copy from.

    if (S_ISDIR(st.st_mode)) {
        mkdir(dst, 0755); // No-op if the directory already exists.
        DIR *dir = opendir(src);
        if (!dir) return false;
        bool ok = true;
        struct dirent *entry;
        while ((entry = readdir(dir)) != nullptr) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            char src_child[MAX_PATH_LENGTH];
            char dst_child[MAX_PATH_LENGTH];
            snprintf(src_child, sizeof(src_child), "%s/%s", src, entry->d_name);
            snprintf(dst_child, sizeof(dst_child), "%s/%s", dst, entry->d_name);
            if (!seed_copy_recursive(src_child, dst_child, policy)) ok = false;
        }
        closedir(dir);
        return ok;
    }

    if (policy == SEED_PRESERVE && path_exists(dst)) return true;
    if (policy == SEED_REFRESH_KEEP_SETTINGS && path_exists(dst)) {
        const char *slash = strrchr(dst, '/');
        if (strcmp(slash ? slash + 1 : dst, "settings.json") == 0) return true;
    }

    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return false;
    }
    char buffer[8192];
    size_t bytes;
    bool ok = true;
    while ((bytes = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (fwrite(buffer, 1, bytes, out) != bytes) {
            ok = false;
            break;
        }
    }
    if (ferror(in)) ok = false;
    fclose(in);
    if (fclose(out) != 0) ok = false;
    if (!ok) {
        // Drop the partial file. The SEED_PRESERVE check above would otherwise treat a truncated
        // copy as already seeded and never replace it.
        remove(dst);
        log_message(LOG_ERROR, "[MAIN] Failed to seed file: %s\n", dst);
    }
    return ok;
}

// True when the data directory was already seeded by this exact version, meaning the recursive walk
// can be skipped entirely.
static bool seed_stamp_matches(const char *support) {
    char stamp_path[MAX_PATH_LENGTH];
    snprintf(stamp_path, sizeof(stamp_path), "%s/%s", support, SEED_STAMP_FILENAME);
    FILE *f = fopen(stamp_path, "rb");
    if (!f) return false;
    char buffer[64];
    size_t n = fread(buffer, 1, sizeof(buffer) - 1, f);
    fclose(f);
    buffer[n] = '\0';
    // Tolerate trailing whitespace so a hand-edited stamp still compares equal.
    while (n > 0 && (buffer[n - 1] == '\n' || buffer[n - 1] == '\r' || buffer[n - 1] == ' ')) {
        buffer[--n] = '\0';
    }
    return strcmp(buffer, ADVANCELY_VERSION) == 0;
}

static void seed_stamp_write(const char *support) {
    char stamp_path[MAX_PATH_LENGTH];
    snprintf(stamp_path, sizeof(stamp_path), "%s/%s", support, SEED_STAMP_FILENAME);
    FILE *f = fopen(stamp_path, "wb");
    if (!f) {
        log_message(LOG_ERROR, "[MAIN] Could not write seed stamp: %s\n", stamp_path);
        return;
    }
    fputs(ADVANCELY_VERSION, f);
    fclose(f);
}

// Seeds the writable user data directory (get_resources_path) from the shipped read-only resources
// (get_application_dir). Runs on macOS, where the bundle location is frequently read-only, and on
// Linux under --use-home-dir, where the install lives in root-owned /usr/share.
//
// Doing this in the app rather than in a launcher script means external packages (AUR, NixOS) do
// not have to mirror this directory list to stay correct. When the data directory resolves back to
// the install directory (Windows, portable Linux) there is nothing to seed and this returns early.
//
// Safe to call every launch: once this version has seeded successfully the walk is skipped entirely.
//
// Returns false only when the shipped resources cannot be found AND the data directory has never
// been populated, so the app would start with no templates or settings at all.
static bool seed_user_data_dir(void) {
    const char *shipped = get_application_dir(); // Read-only source (install dir or .app bundle).
    const char *data = get_resources_path();     // Writable destination.

    // Portable layouts resolve both to the same place, and so does macOS when HOME is unavailable.
    if (strcmp(shipped, data) == 0) return true;

    char shipped_templates[MAX_PATH_LENGTH];
    char data_templates[MAX_PATH_LENGTH];
    snprintf(shipped_templates, sizeof(shipped_templates), "%s/templates", shipped);
    snprintf(data_templates, sizeof(data_templates), "%s/templates", data);
    bool data_populated = path_exists(data_templates);

    // A misplaced resources folder (not next to Advancely.app on macOS) leaves nothing to seed from.
    // Never write the stamp in that case, otherwise putting the folder back would not reseed.
    if (!path_exists(shipped_templates)) {
        log_message(LOG_ERROR, "[MAIN] Shipped resources not found at: %s\n", shipped);
        return data_populated;
    }

    // Recursive: ~/.local/share may not exist yet on a fresh Linux account. macOS always has
    // ~/Library/Application Support, but creating it recursively is harmless there.
    fs_ensure_directory_exists(data);

    // Version-gated: without this every launch stat()s the whole tree before the window opens,
    // which grows with the shipped asset count. A stamp without templates is stale (written by an
    // older build that seeded from a missing resources folder), so it does not count.
    if (data_populated && seed_stamp_matches(data)) return true;

    // SEED_REFRESH for content the app ships and updates, SEED_PRESERVE for anything the user owns.
    // fonts/ and gui/ receive user imports at runtime, so they must never be clobbered.
    // reference_files/ is seeded so the Help button opens a folder that exists even when the
    // bundle is translocated to a read-only path.
    struct SeedEntry {
        const char *name;
        SeedPolicy policy;
    };
    const SeedEntry entries[] = {
        {"templates", SEED_REFRESH},       // Updated default templates reach users here.
        {"ca_certificates", SEED_REFRESH}, // The cert bundle must not go stale.
        {"reference_files", SEED_REFRESH}, // Pure reference material, never user-edited.
        {"config", SEED_REFRESH_KEEP_SETTINGS}, // Official presets refresh, the user's settings.json stays.
        {"notes", SEED_PRESERVE},          // The user's notes and their manifest.
        {"fonts", SEED_PRESERVE},          // User-imported fonts live alongside the defaults.
        {"gui", SEED_PRESERVE},            // User-imported backgrounds live alongside the defaults.
        // Icons are by far the largest subtree (~111 MB, ~4700 files). SEED_PRESERVE keeps updates
        // cheap: only genuinely new icons are copied, rather than rewriting everything each version.
        // It also protects icons the user imported along with a template.
        {"icons", SEED_PRESERVE},
    };

    bool ok = true;
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
        char src[MAX_PATH_LENGTH];
        char dst[MAX_PATH_LENGTH];
        snprintf(src, sizeof(src), "%s/%s", shipped, entries[i].name);
        snprintf(dst, sizeof(dst), "%s/%s", data, entries[i].name);
        if (!seed_copy_recursive(src, dst, entries[i].policy)) ok = false;
    }

    if (!ok) {
        // Leave the stamp unwritten so the next launch retries rather than caching a partial seed.
        log_message(LOG_ERROR, "[MAIN] User data directory seeded with errors: %s. "
                    "Retrying on next launch.\n", data);
        return true;
    }

    seed_stamp_write(data);
    log_message(LOG_INFO, "[MAIN] User data directory ready: %s\n", data);
    return true;
}
#endif

// ============================ AUTO-UPDATE FLOW ============================
// The update runs on a worker thread so the main thread can render a live progress
// bar while it works. The worker only touches files and the thread-safe logger.

enum UpdateStage {
    UPDATE_STAGE_NONE = 0,
    UPDATE_STAGE_PROMPT,
    UPDATE_STAGE_DOWNLOADING,
    UPDATE_STAGE_EXTRACTING,
    UPDATE_STAGE_APPLYING,
    UPDATE_STAGE_DONE,
    UPDATE_STAGE_FAILED
};

struct UpdateWorker {
    SDL_Thread *thread;
    SDL_AtomicInt stage; // UpdateStage, written by worker, read by main.
    SDL_AtomicInt progress; // Progress within the current stage, 0..1000 (per-mille).
    char download_url[256];
    char exe_path[MAX_PATH_LENGTH];
    char fail_reason[256];
};

static UpdateWorker g_update_worker;
static char g_pending_release_url[256];
static bool g_update_modal_should_open = false;

static void update_progress_sink(void *user, double fraction) {
    SDL_AtomicInt *progress = (SDL_AtomicInt *) user;
    SDL_SetAtomicInt(progress, (int) (fraction * 1000.0));
}

// Extracts update.zip into update_temp/, reporting per-file progress. Runs on the worker thread.
static bool extract_update_zip(UpdateWorker *w) {
    mz_zip_archive zip_archive;
    memset(&zip_archive, 0, sizeof(zip_archive));

    if (!mz_zip_reader_init_file(&zip_archive, "update.zip", 0)) {
        log_message(LOG_ERROR, "[UPDATE] Failed to open update.zip for extraction.\n");
        snprintf(w->fail_reason, sizeof(w->fail_reason), "Failed to open the downloaded update file.");
        remove("update.zip");
        return false;
    }

    const char *temp_dir = "update_temp";
    if (path_exists(temp_dir)) {
        delete_directory_recursively(temp_dir);
    }
#ifdef _WIN32
    _mkdir(temp_dir);
#else
    mkdir(temp_dir, 0755);
#endif

    mz_uint total_files = mz_zip_reader_get_num_files(&zip_archive);
    for (mz_uint i = 0; i < total_files; i++) {
        mz_zip_archive_file_stat file_stat;
        if (!mz_zip_reader_file_stat(&zip_archive, i, &file_stat)) continue;

        char out_path[MAX_PATH_LENGTH];
        snprintf(out_path, sizeof(out_path), "%s/%s", temp_dir, file_stat.m_filename);

        if (file_stat.m_is_directory) {
#ifdef _WIN32
            _mkdir(out_path);
#else
            mkdir(out_path, 0755);
#endif
        } else {
            mz_zip_reader_extract_to_file(&zip_archive, i, out_path, 0);
        }

        SDL_SetAtomicInt(&w->progress, (int) (((i + 1) * 1000) / (total_files ? total_files : 1)));
    }

    mz_zip_reader_end(&zip_archive);
    remove("update.zip");
    return true;
}

// Worker thread: download -> extract -> apply, publishing stage + progress via atomics.
static int SDLCALL update_worker_fn(void *data) {
    UpdateWorker *w = (UpdateWorker *) data;

    // --- Download ---
    SDL_SetAtomicInt(&w->progress, 0);
    SDL_SetAtomicInt(&w->stage, UPDATE_STAGE_DOWNLOADING);
    if (!download_update_zip(w->download_url, update_progress_sink, &w->progress)) {
        snprintf(w->fail_reason, sizeof(w->fail_reason),
                 "Failed to download the update.\nPlease check advancely_log.txt for details.");
        SDL_SetAtomicInt(&w->stage, UPDATE_STAGE_FAILED);
        return 0;
    }

    // --- Extract ---
    SDL_SetAtomicInt(&w->progress, 0);
    SDL_SetAtomicInt(&w->stage, UPDATE_STAGE_EXTRACTING);
    if (!extract_update_zip(w)) {
        SDL_SetAtomicInt(&w->stage, UPDATE_STAGE_FAILED);
        return 0;
    }

    // --- Apply ---
    SDL_SetAtomicInt(&w->progress, 1000);
    SDL_SetAtomicInt(&w->stage, UPDATE_STAGE_APPLYING);
    if (apply_update(w->exe_path)) {
        SDL_SetAtomicInt(&w->stage, UPDATE_STAGE_DONE);
    } else {
        snprintf(w->fail_reason, sizeof(w->fail_reason),
                 "Could not apply the update.\nPlease check advancely_log.txt for details.");
        SDL_SetAtomicInt(&w->stage, UPDATE_STAGE_FAILED);
    }
    return 0;
}

// Opens a local folder or URL in the system's default handler.
static void update_open_path(const char *target) {
    if (!target || target[0] == '\0') return;

    bool is_url = (strncmp(target, "http://", 7) == 0 || strncmp(target, "https://", 8) == 0);
    if (is_url) {
        SDL_OpenURL(target);
        return;
    }
#ifdef _WIN32
    ShellExecuteA(nullptr, "open", target, nullptr, nullptr, SW_SHOW);
#elif defined(__APPLE__)
    char command[MAX_PATH_LENGTH + 16];
    snprintf(command, sizeof(command), "open \"%s\"", target);
    (void) system(command);
#else
    char command[MAX_PATH_LENGTH + 16];
    snprintf(command, sizeof(command), "xdg-open \"%s\"", target);
    (void) system(command);
#endif
}

int main(int argc, char *argv[]) {
    // Seed random number generator once at startup
    srand(time(nullptr));

    // --- 1. MACOS BUNDLE & TRANSLOCATION FIX ---
#if defined(__APPLE__)
    char mac_exe_path[MAX_PATH_LENGTH];
    if (get_executable_path(mac_exe_path, sizeof(mac_exe_path))) {
        // --- DETECT APP TRANSLOCATION ---
        // If this string appears, the app is running in a read-only sandbox
        if (strstr(mac_exe_path, "AppTranslocation")) {
            // Initialize SDL just for the message box
            if (!SDL_Init(SDL_INIT_VIDEO)) {
                printf("CRITICAL: App Translocation detected, but SDL_Init failed.\n");
                return EXIT_FAILURE;
            }

            const char *title = "macOS Security Notice";
            char message[2048]; // Allocated buffer for dynamic message

            snprintf(message, sizeof(message),
                     "macOS marked Advancely as downloaded from the internet, so it runs a hidden, "
                     "read-only copy instead of your real files (App Translocation). This can happen "
                     "even if Advancely is already in your Applications folder.\n\n"
                     "The hidden copy is here (you will not find it in Finder):\n%s\n\n"
                     "TO FIX THIS:\n"
                     "1. Open the 'Terminal' app.\n"
                     "2. Type this, followed by a space:\n"
                     "   xattr -dr com.apple.quarantine\n"
                     "3. In Finder, select both 'Advancely.app' and the 'resources' folder, drag them "
                     "into the Terminal window, then press Enter.\n"
                     "4. Start Advancely again.",
                     mac_exe_path);

            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title, message, nullptr);
            SDL_Quit();
            return EXIT_FAILURE;
        }

        // Check if we are running inside an app bundle (Normal Logic)
        char *app_bundle_pos = strstr(mac_exe_path, ".app/");
        if (app_bundle_pos) {
            // We need to go up 4 levels from executable to get the folder CONTAINING the .app
            char base_dir[MAX_PATH_LENGTH];
            if (get_parent_directory(mac_exe_path, base_dir, sizeof(base_dir), 4)) {
                if (chdir(base_dir) != 0) {
                    printf("[MAIN] Failed to change directory to: %s\n", base_dir);
                } else {
                    printf("[MAIN] macOS Bundle detected. Set CWD to: %s\n", base_dir);
                }
            }
        }
    }
#endif

    // TODO: Handle proper quitting for github action runners 5s test
    // Add a simple test/version flag that can run without a GUI
    // This communicates with the build.yml file, where the gtimeout or timeout are
    bool is_test_mode = false;
    bool is_overlay_mode = false;
    bool is_profiling = false;
    float profile_interval = 5.0f;

    // MODIFIED: Robust Argument Parsing Loop
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0) {
            // Prints version string
            printf("Advancely version: %s\n", ADVANCELY_VERSION);
            return 0; // Exit Advancely
        } else if (strcmp(argv[i], "--relay-test") == 0) {
            // Self-contained TLS+pinning smoke test against the configured relay.
            // Used while standing up the relay transport; harmless to keep around.
            return relay_smoke_test() ? 0 : 1;
        } else if (strcmp(argv[i], "--test-mode") == 0) {
            is_test_mode = true;
        } else if (strcmp(argv[i], "--updated") == 0) {
            // For updated popup
            g_show_release_notes_on_startup = true;
            log_message(LOG_INFO, "[DEBUG] --updated flag DETECTED.\n");
        } else if (strcmp(argv[i], "--update") == 0) {
            // Opens the update prompt on startup, even when already on the latest version.
            g_force_update_prompt = true;
            printf("[CLI] Update prompt forced via command line.\n");
        } else if (strcmp(argv[i], "--overlay") == 0) {
            // Only running overlay
            is_overlay_mode = true;
        } else if (strcmp(argv[i], "--profiler") == 0) {
            // Per-frame timing breakdown written to advancely_profile_log.txt.
            // Optional argument: report interval in seconds (default 5).
            is_profiling = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                profile_interval = (float) atof(argv[i + 1]);
                i++;
            }
            printf("[CLI] Frame profiling enabled (report every %.2fs).\n", (double) profile_interval);
        } else if (strcmp(argv[i], "--disable-updater") == 0) {
            // Temporarily disables updater
            g_disable_updater = true;
            printf("[CLI] Auto-updater disabled via command line.\n");
        } else if (strcmp(argv[i], "--settings-file") == 0) {
            // custom settings file path
            if (i + 1 < argc) {
                strncpy(g_custom_settings_path, argv[i + 1], MAX_PATH_LENGTH - 1);
                g_custom_settings_path[MAX_PATH_LENGTH - 1] = '\0';
                i++; // Skip the next argument as we consumed it
                printf("[CLI] Using custom settings file: %s\n", g_custom_settings_path);
            } else {
                fprintf(stderr, "[CLI] Error: --settings-file requires a path argument.\n");
            }
        }
#ifdef __linux__
        else if (strcmp(argv[i], "--use-home-dir") == 0) {
            // Use the home directory for config files on Linux
            g_use_home_dir = true;
            printf("[CLI] Using home directory.\n");
        }
#endif
    }

    // TODO: DEBUG FOR AUTO-UPDATE TESTING -> SET FLAG AT THE TOP OF THE FILE
#ifdef MANUAL_UPDATE_TEST
    log_init(true); // Init logger to see update messages, also log overlay messages
    printf("[MANUAL TEST] Triggering apply_update()...\n");
    char exe_path[MAX_PATH_LENGTH];
    if (get_executable_path(exe_path, sizeof(exe_path))) {
        if (apply_update(exe_path)) {
            printf("[MANUAL TEST] apply_update() initiated. Exiting application to allow updater to run.\n");
            log_close();
            return EXIT_SUCCESS; // Exit cleanly to let the script take over
        } else {
            printf("[MANUAL TEST] apply_update() failed to start.\n");
        }
    }
    log_close();
    return EXIT_FAILURE; // Exit if it failed
#endif
    // --- END OF TEST BLOCK ---

    // As we're not only using SDL_main() as our entry point
    SDL_SetMainReady();


    // Post-update logic
    if (g_show_release_notes_on_startup) {
        // DEBUG PRINT 2: Confirm we are entering the logic block to read the file.
        log_message(LOG_ERROR, "[DEBUG] Attempting to open 'update_url.txt'...\n");
        // Create file with something like: // Will have something like: https://github.com/LNXSeus/Advancely/releases/tag/v0.9.51
        FILE *f = fopen("update_url.txt", "r");
        if (f) {
            // DEBUG PRINT 3: Confirm the file was opened successfully.
            log_message(LOG_ERROR, "[DEBUG] 'update_url.txt' opened successfully.\n");
            // Read the URL from the file
            (void) fgets(release_url_buffer, sizeof(release_url_buffer), f);
            fclose(f);

            // Trim trailing newline characters
            release_url_buffer[strcspn(release_url_buffer, "\r\n")] = 0;

            // DEBUG PRINT 4: Show the content read from the file.
            log_message(LOG_ERROR, "[DEBUG] URL read from file: \"%s\"", release_url_buffer);

            if (release_url_buffer[0] != '\0') {
                // DEBUG PRINT 5: Confirm the flag to show the window is being set.
                log_message(LOG_ERROR, "[DEBUG] URL is valid.\n");
            } else {
                log_message(LOG_ERROR, "[DEBUG] URL is empty, falling back to this version's release page.\n");
            }
        } else {
            // DEBUG PRINT 3 (Failure Case): This is the most likely error when testing manually.
            log_message(
                LOG_ERROR,
                "[DEBUG] FAILED to open 'update_url.txt'. The file does not exist in the current directory.\n");
        }

        // The URL file only exists right after an actual auto-update, so running with --updated by
        // hand would otherwise show nothing at all. Fall back to this version's release page.
        if (release_url_buffer[0] == '\0') {
            snprintf(release_url_buffer, sizeof(release_url_buffer),
                     "https://github.com/LNXSeus/Advancely/releases/tag/%s", ADVANCELY_VERSION);
        }
        show_release_notes_window = true; // Set the flag for the UI loop
        log_message(LOG_ERROR, "[DEBUG] show_release_notes_window set to true. URL: \"%s\"\n", release_url_buffer);
        // Whether it succeeded or not, delete the flag file and unset the global flag
        remove("update_url.txt");
        g_show_release_notes_on_startup = false;
    }

    // If we are in overlay mode, run a separate, simplified main loop.
    if (is_overlay_mode) {
        log_init(true); // Each process needs its own log, advancely_overlay_log.txt
        log_message(LOG_INFO, "[OVERLAY PROCESS] Starting in overlay-only mode.\n");

        // Only ever one overlay window. Without this a manual --overlay launch on top of the
        // tracker's own overlay would give two windows reading the same shared memory and both
        // writing their geometry back to settings.json on exit.
        if (!overlay_instance_lock_acquire()) {
            log_message(LOG_ERROR, "[OVERLAY PROCESS] An overlay is already running. Exiting.\n");
            print_console_error("[Advancely] An overlay window is already open. Only one can run at a time.\n");
            log_close();
            SDL_Quit();
            // Nonzero: the tracker reads the overlay's exit code to tell a failed launch from the
            // user closing the overlay window, and this is a failed launch.
            return EXIT_FAILURE;
        }

        // static: AppSettings is large (fixed coop arrays); keep it off the stack
        // to avoid a stack overflow in the chkstk probe at startup.
        static AppSettings settings;
        settings_load(&settings);
        log_set_settings(&settings);

        // Force SDL to use the reliable software renderer instead of hardware drivers.
        // SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");

        if (!TTF_Init()) {
            log_message(LOG_ERROR, "[OVERLAY PROCESS] Failed to init TTF: %s\n", SDL_GetError());
            SDL_Quit();
            return 1;
        }

        Overlay *overlay = nullptr;
        if (!overlay_new(&overlay, &settings)) {
            log_message(LOG_ERROR, "[OVERLAY PROCESS] overlay_new() failed.\n");
            TTF_Quit();
            SDL_Quit();
            return 1;
        }

        // Open existing shared memory and mutex
        log_message(LOG_INFO, "[OVERLAY IPC] Opening shared memory and mutex...\n");

        // The tracker owns both IPC objects, so failing to open them means it isn't running. That's
        // the common mistake when launching the overlay by hand, so say so in the terminal instead
        // of only in the log file.
        const char *tracker_not_running_msg =
                "[Advancely] Cannot start the overlay: Advancely is not running.\n"
                "            Start Advancely first, then launch the overlay again with --overlay.\n";
#ifdef _WIN32
        overlay->h_mutex = OpenMutexA(MUTEX_ALL_ACCESS, FALSE, MUTEX_NAME);

        if (overlay->h_mutex == nullptr) {
            log_message(LOG_ERROR, "[OVERLAY IPC] Failed to open mutex. Is the tracker running? Error: %lu\n",
                        GetLastError());
            print_console_error(tracker_not_running_msg);
            overlay_free(&overlay, &settings);
            return 1;
        }

        overlay->h_map_file = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, SHARED_MEM_NAME);
        overlay->p_shared_data = (SharedData *) MapViewOfFile(overlay->h_map_file, FILE_MAP_ALL_ACCESS, 0, 0,
                                                              sizeof(SharedData));

        if (overlay->p_shared_data == nullptr) {
            log_message(LOG_ERROR, "[OVERLAY IPC] Failed to map shared memory. Is the tracker running?\n");
            print_console_error(tracker_not_running_msg);
            overlay_free(&overlay, &settings); // Cleans up SDL stuff as well
            return 1;
        }

#else
        overlay->mutex = sem_open(MUTEX_NAME, 0);

        if (overlay->mutex == SEM_FAILED) {
            log_message(LOG_ERROR, "[OVERLAY IPC] Failed to open semaphore/mutex. Is the tracker running?\n");
            print_console_error(tracker_not_running_msg);
            overlay_free(&overlay, &settings);
            return 1;
        }

        overlay->shm_fd = shm_open(SHARED_MEM_NAME, O_RDONLY, 0666);
        overlay->p_shared_data = (SharedData *) mmap(0, sizeof(SharedData), PROT_READ, MAP_SHARED, overlay->shm_fd, 0);

        if (overlay->p_shared_data == MAP_FAILED) {
            log_message(LOG_ERROR, "[OVERLAY IPC] Failed to map shared memory. Is the tracker running?\n");
            print_console_error(tracker_not_running_msg);
            overlay_free(&overlay, &settings); // Cleans up SDL stuff as well
            return 1;
        }
#endif

        // This local struct will hold the REBUILT data.
        TemplateData live_template_data{};

        // We create a "proxy" tracker struct to pass to the render functions.
        Tracker proxy_tracker{};
        proxy_tracker.template_data = &live_template_data; // Point it to our local rebuilt data

        // Co-op contributor faces (Compact mode) need the skin cache in this process too: the tracker
        // and overlay run as separate processes, each with its own cache. Started only after IPC setup
        // succeeded so the earlier error-exit paths don't have to join the worker thread.
        skin_cache_init(overlay->renderer);

        bool is_running = true;
        Uint32 last_frame_time = SDL_GetTicks();

        // Unified OVERLAY LOOP -------------------------------------------------
        while (is_running) {
            // Separate loop for the overlay process -> with it's own framerate

            Uint32 current_time = SDL_GetTicks();
            float deltaTime = (float) (current_time - last_frame_time) / 1000.0f;
            last_frame_time = current_time;

            // Cap deltaTime so a stall (system sleep, window drag, debugger break) can't hand the timers
            // a huge step: the social line would otherwise flip every frame until it caught up.
            const float MAX_OVERLAY_DELTATIME = 0.25f;
            if (deltaTime > MAX_OVERLAY_DELTATIME) {
                deltaTime = MAX_OVERLAY_DELTATIME;
            }

            // overlay_heapcheck("frame_start"); // TEMP DEBUG

            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                    is_running = false;
                }
                // Minimal event handling for the overlay window
                overlay_events(overlay, &event, &is_running, &deltaTime, &settings);
            }
            // overlay_heapcheck("after_events"); // TEMP DEBUG

            if (overlay->p_shared_data) {
#ifdef _WIN32
                DWORD wait_result = WaitForSingleObject(overlay->h_mutex, 50);
                if (wait_result == WAIT_OBJECT_0) {
#else
                    if (sem_wait(overlay->mutex) == 0) {
#endif
                    // --- Critical Section: We have the lock ---

                    // If main process is shut down, shut down overlay
                    if (overlay->p_shared_data->shutdown_requested) {
                        is_running = false;
                    }


                    if (overlay->p_shared_data->data_size > 0) {
                        // Define the same header struct to read the data.
                        OverlayIPCHeader header;
                        char *buffer_head = overlay->p_shared_data->buffer;

                        // 1. Read the header from the start of the buffer.
                        memcpy(&header, buffer_head, sizeof(OverlayIPCHeader));

                        // 2. Update the proxy tracker with the live data from the header.
                        strncpy(proxy_tracker.world_name, header.world_name, MAX_PATH_LENGTH - 1);
                        proxy_tracker.world_name[MAX_PATH_LENGTH - 1] = '\0';
                        proxy_tracker.time_since_last_update = header.time_since_last_update;

                        // Refresh the top-bar labels live from the header so a template/
                        // version/category change updates the overlay without a restart.
                        // overlay_render reads these from settings->..., so update that copy.
                        strncpy(settings.version_str, header.version_str, sizeof(settings.version_str) - 1);
                        settings.version_str[sizeof(settings.version_str) - 1] = '\0';
                        strncpy(settings.display_version_str, header.display_version_str,
                                sizeof(settings.display_version_str) - 1);
                        settings.display_version_str[sizeof(settings.display_version_str) - 1] = '\0';
                        strncpy(settings.category_display_name, header.category_display_name,
                                sizeof(settings.category_display_name) - 1);
                        settings.category_display_name[sizeof(settings.category_display_name) - 1] = '\0';

                        // Live co-op view state for Compact-mode contributor faces (the overlay has no
                        // g_coop_ctx). Copied onto the Overlay so the render path can read it via `o`.
                        overlay->coop_lobby_active = header.coop_lobby_active;
                        overlay->coop_all_players_view = header.coop_all_players_view;
                        strncpy(overlay->coop_selected_uuid, header.coop_selected_uuid,
                                sizeof(overlay->coop_selected_uuid) - 1);
                        overlay->coop_selected_uuid[sizeof(overlay->coop_selected_uuid) - 1] = '\0';
                        overlay->coop_selected_offline = header.coop_selected_offline;
                        int hdr_lc = header.coop_lobby_count;
                        if (hdr_lc < 0) hdr_lc = 0;
                        if (hdr_lc > COOP_MAX_LOBBY) hdr_lc = COOP_MAX_LOBBY;
                        overlay->coop_lobby_count = hdr_lc;
                        for (int i = 0; i < hdr_lc; i++) {
                            strncpy(overlay->coop_lobby[i].uuid, header.coop_lobby[i].uuid,
                                    sizeof(overlay->coop_lobby[i].uuid) - 1);
                            overlay->coop_lobby[i].uuid[sizeof(overlay->coop_lobby[i].uuid) - 1] = '\0';
                            overlay->coop_lobby[i].is_offline = header.coop_lobby[i].is_offline;
                        }

                        // Only deserialize the heavy template data if it's actually there (size > header)
                        if (overlay->p_shared_data->data_size > sizeof(OverlayIPCHeader)) {
                            buffer_head += sizeof(OverlayIPCHeader); // Move pointer past the header.

                            // 3. Free the template data from the PREVIOUS frame.
                            free_deserialized_data(&live_template_data);
                            // overlay_heapcheck("after_free_deserialized"); // TEMP DEBUG

                            // 4. Deserialize the main template data, which starts AFTER the header.
                            deserialize_template_data(buffer_head, &live_template_data);
                            // overlay_heapcheck("after_deserialize"); // TEMP DEBUG
                        }
                    }
                    // --- End of Critical Section ---
#ifdef _WIN32
                    ReleaseMutex(overlay->h_mutex);
#else
                    sem_post(overlay->mutex);
#endif
                }
#ifdef _WIN32
                else if (wait_result == WAIT_ABANDONED) {
                    log_message(
                        LOG_ERROR, "[OVERLAY IPC] Main tracker process terminated unexpectedly. Shutting down.\n");
                    is_running = false;
                }
#endif
            }


            // overlay_heapcheck("after_ipc_block"); // TEMP DEBUG

            // Promote any worker-decoded contributor faces into textures before rendering.
            skin_cache_pump();
            // overlay_heapcheck("after_skin_pump"); // TEMP DEBUG

            // The update and render functions now receive live data!
            overlay_update(overlay, &deltaTime, &proxy_tracker, &settings);
            // overlay_heapcheck("after_overlay_update"); // TEMP DEBUG
            overlay_render(overlay, &proxy_tracker, &settings);
            // overlay_heapcheck("after_overlay_render"); // TEMP DEBUG

            float frame_target_time = 1000.0f / settings.overlay_fps; // Overlay has it's own FPS limit
            const float frame_time = (float) SDL_GetTicks() - (float) current_time;
            if (frame_time < frame_target_time) {
                SDL_Delay((Uint32) (frame_target_time - frame_time));
            }
        } // END OF OVERLAY LOOP

        // Clean up IPC handles
#ifdef _WIN32
        UnmapViewOfFile(overlay->p_shared_data);
        CloseHandle(overlay->h_map_file);
        CloseHandle(overlay->h_mutex);
#else
        munmap(overlay->p_shared_data, sizeof(SharedData));
        close(overlay->shm_fd);
        sem_close(overlay->mutex);
#endif

        // Final cleanup call before exiting
        free_deserialized_data(&live_template_data);

        // Persist the overlay's final position/size on shutdown. This is the ONLY
        // place the overlay writes geometry — per-move saves are avoided to prevent
        // spurious tracker dmon reloads.
        if (overlay && overlay->window) {
            SDL_GetWindowPosition(overlay->window, &settings.overlay_window.x, &settings.overlay_window.y);
            // Compact mode auto-fits its window every frame, so its size is transient - keep the
            // user's configured width/height (used by the belt/page modes) instead of overwriting it.
            if (settings.overlay_render_mode != OVERLAY_RENDER_MODE_COMPACT) {
                int w, h;
                SDL_GetWindowSize(overlay->window, &w, &h);
                settings.overlay_window.w = w;
                settings.overlay_window.h = overlay->layout_height;
            }
            settings_save(&settings, nullptr, SAVE_CONTEXT_OVERLAY_GEOM);
        }

        // Join the skin-cache worker and free its textures before the renderer is destroyed.
        skin_cache_shutdown();

        overlay_free(&overlay, &settings);
        TTF_Quit();
        SDL_Quit();
        log_close();

        return 0; // End the overlay process here
    }

    // Original code ruNs if not in overlay mode
    // Satisfying Werror
    (void) argc;
    (void) argv;

    // Initialize the logger at the very beginning
    log_init(false); // Just the main log file

#if defined(__APPLE__) || defined(__linux__)
    // Where the install location is read-only (the macOS bundle, and /usr/share on packaged Linux)
    // all user-writable data lives in a separate data directory. Seed it from the shipped resources
    // before anything reads or writes settings, templates or the single-instance lock. Only the main
    // process seeds; the overlay child is spawned later and inherits the populated directory.
    // No-ops on portable layouts, where both paths resolve to the same directory.
    if (!seed_user_data_dir() && !is_test_mode) {
#if defined(__APPLE__)
        if (!SDL_WasInit(SDL_INIT_VIDEO)) SDL_Init(SDL_INIT_VIDEO);
        show_error_message("Resources Folder Missing",
                           "Advancely cannot find its 'resources' folder.\n\n"
                           "The 'resources' folder must be in the same folder as 'Advancely.app'. "
                           "Both come in the download, so keep them together.\n\n"
                           "TO FIX THIS:\n"
                           "1. Quit Advancely.\n"
                           "2. Put 'Advancely.app' and 'resources' in the same folder.\n"
                           "3. Start Advancely again.");
        log_close();
        return EXIT_FAILURE;
#endif
    }
#endif

#if !defined(__APPLE__)
    // Check for write permissions in the current directory before doing anything else.
    // Skipped on macOS: all user-writable data lives in ~/Library/Application Support/Advancely
    // (seeded above), so a read-only bundle location must not abort startup.
    FILE *write_test = fopen(".advancely-write-test", "w");
    if (write_test == nullptr) {
        // Get current working directory for the error message
        char cwd[MAX_PATH_LENGTH];
        if (GetCurrentDir(cwd, sizeof(cwd)) == nullptr) {
            strncpy(cwd, "Unknown Directory", sizeof(cwd));
        }

        char error_msg[MAX_PATH_LENGTH + 512];
        snprintf(error_msg, sizeof(error_msg),
                 "Advancely does not have permission to write files in the current working directory:\n"
                 "%s\n\n"
                 "Please move the application to a user-writable location (e.g., Desktop or Documents) and run it again.",
                 cwd);

        // Initialize SDL video subsystem just to be able to show a message box if possible
        if (!SDL_WasInit(SDL_INIT_VIDEO)) SDL_Init(SDL_INIT_VIDEO);

        show_error_message("Permission Error", error_msg);
        log_message(LOG_ERROR, "CRITICAL: Failed to get write permissions in directory: %s. Exiting.\n", cwd);
        log_close();
        return EXIT_FAILURE;
    }
    fclose(write_test);
    remove(".advancely-write-test");
#endif

    // --- Single-instance guard --------------------------------------------------
    // Two full Advancely instances both write settings.json with no cross-process
    // coordination, which races and corrupts the file. The overlay child process
    // (--overlay) returned above, so this only runs for the main tracker. If an
    // instance is already running, focus it and exit. Skipped under --test-mode so
    // CI smoke tests are never blocked by a stray window.
    if (!is_test_mode) {
#ifdef _WIN32
        HANDLE h_single_instance = CreateMutexA(nullptr, TRUE, "AdvancelyAppInstanceMutex");
        if (h_single_instance == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) {
            log_message(LOG_INFO, "[MAIN] Another Advancely instance is already running. Focusing it and exiting.\n");
            HWND existing = FindWindowA(nullptr, TRACKER_TITLE);
            if (existing) {
                if (IsIconic(existing)) ShowWindow(existing, SW_RESTORE);
                SetForegroundWindow(existing);
            }
            if (h_single_instance) CloseHandle(h_single_instance);
            log_close();
            return EXIT_SUCCESS;
        }
        // Handle is intentionally left open for the process lifetime to hold the
        // named mutex; the OS releases it on exit.
#else
        // Anchor the lock to the settings file's location (not the CWD) so the
        // guard works regardless of where the app was launched from, and so two
        // instances using genuinely separate --settings-file configs can coexist.
        char lock_path[1088];
        snprintf(lock_path, sizeof(lock_path), "%s.lock", get_settings_file_path());
        int single_instance_fd = open(lock_path, O_CREAT | O_RDWR, 0644);
        if (single_instance_fd >= 0 && flock(single_instance_fd, LOCK_EX | LOCK_NB) != 0) {
            log_message(LOG_INFO, "[MAIN] Another Advancely instance is already running. Exiting.\n");
            close(single_instance_fd);
            log_close();
            return EXIT_SUCCESS;
        }
        // fd intentionally left open to hold the flock for the process lifetime;
        // the kernel releases it on exit.
#endif
    }
    // ----------------------------------------------------------------------------

    // Expect the worst
    bool exit_status = EXIT_FAILURE;
    bool dmon_initialized = false; // Make sure dmon is initialized

    // Load settings ONCE at the start and check if file was incomplete to use default values
    // Note: This calls get_settings_file_path(), which now respects the CLI override.
    // static: AppSettings is large (fixed coop arrays); keep it off the stack to
    // avoid a stack overflow in the chkstk probe at startup.
    static AppSettings app_settings;

    if (settings_load(&app_settings)) {
        // ----- This is the only if statement with print_debug_status outside of logger -----------
        if (app_settings.print_debug_status) {
            log_message(LOG_INFO, "[MAIN] Settings file was incomplete or missing, saving with default values.\n");
        }
        settings_save(&app_settings, nullptr, SAVE_CONTEXT_ALL); // Save complete settings back to the file
    }

    // --test-mode checks that every settings.json key is registered for the "Load Preset" popup. A
    // missing one is logged and turns the exit code into a failure; a normal launch never runs this.
    bool preset_key_list_incomplete = false;
    if (is_test_mode) {
        int unlisted = preset_key_list_report_unlisted(&app_settings);
        if (unlisted != 0) {
            preset_key_list_incomplete = true;
            log_message(LOG_ERROR, "[TEST MODE] PRESET_KEY_LIST check FAILED (%d %s).\n", unlisted,
                        unlisted == 1 ? "key" : "keys");
        } else {
            printf("[TEST MODE] PRESET_KEY_LIST check passed: every settings.json key is registered.\n");
            fflush(stdout);
        }
    }

    // Control welcome window visibility based on settings
    show_welcome_window = app_settings.show_welcome_on_startup;

    // Count this launch and decide whether to show the one-time support ask. It only fires for
    // users who turned the welcome window off, so they aren't asked twice in one session.
    app_settings.launch_count++;
    if (!app_settings.support_prompt_shown && !app_settings.show_welcome_on_startup &&
        app_settings.launch_count >= SUPPORT_PROMPT_LAUNCH_THRESHOLD) {
        show_support_milestone_window = true;
    }
    settings_save(&app_settings, nullptr, SAVE_CONTEXT_ALL);

    log_set_settings(&app_settings); // Give the logger access to the settings

    Tracker *tracker = nullptr; // pass address to function

    // Variable to hold the ID of our saves watcher
    dmon_watch_id saves_watcher_id = {0}; // Initialize to a known invalid state (id=0)

    // Every process that creates a window must call SDL_Init first.
    if (!SDL_Init(SDL_FLAGS)) {
        log_message(LOG_ERROR, "[MAIN] Failed to init SDL: %s\n", SDL_GetError());
        log_close();
        return EXIT_FAILURE;
    }

    // Initialize SDL ttf
    if (!TTF_Init()) {
        log_message(LOG_ERROR, "[MAIN] Failed to initialize SDL_ttf: %s\n", SDL_GetError());
        log_close();
        return EXIT_FAILURE;
    }

    // OS-level hotkeys. Only the tracker process registers them (the overlay process returned
    // long before this point), and a failure here is never fatal: every binding simply keeps
    // working as a window-focused hotkey.
    if (!global_hotkeys_init()) {
        log_message(LOG_ERROR, "[MAIN] Global hotkeys unavailable; bindings stay window-focused.\n");
    }

    // --- Out-of-bounds window position check ---
    // If a saved window position is off all current displays (e.g. after a
    // monitor was disconnected), reset it and warn the user.
    bool tracker_oob = !is_window_on_screen(
        app_settings.tracker_window.x, app_settings.tracker_window.y,
        app_settings.tracker_window.w, app_settings.tracker_window.h);
    bool overlay_oob = !is_window_on_screen(
        app_settings.overlay_window.x, app_settings.overlay_window.y,
        app_settings.overlay_window.w, app_settings.overlay_window.h);

    if (tracker_oob || overlay_oob) {
        char oob_msg[512];
        snprintf(oob_msg, sizeof(oob_msg),
                 "%s%s%sWindow position(s) have been reset to the center of your screen.",
                 tracker_oob ? "Tracker window is off-screen.\n" : "",
                 overlay_oob ? "Overlay window is off-screen.\n" : "",
                 (tracker_oob || overlay_oob) ? "\n" : "");
        show_error_message("Window Out of Bounds", oob_msg);

        if (tracker_oob) {
            app_settings.tracker_window.x = DEFAULT_WINDOW_POS;
            app_settings.tracker_window.y = DEFAULT_WINDOW_POS;
        }
        if (overlay_oob) {
            app_settings.overlay_window.x = DEFAULT_WINDOW_POS;
            app_settings.overlay_window.y = DEFAULT_WINDOW_POS;
        }
        // Persist the reset immediately so it survives a crash during init
        settings_save(&app_settings, nullptr, SAVE_CONTEXT_TRACKER_GEOM);
        if (overlay_oob)
            settings_save(&app_settings, nullptr, SAVE_CONTEXT_OVERLAY_GEOM);
    }
    // --- End out-of-bounds check ---

    // Initialize co-op networking context
    CoopNetContext coop_ctx;
    if (!coop_net_init(&coop_ctx)) {
        log_message(LOG_ERROR, "[MAIN] Failed to initialize co-op networking.\n");
    }
    g_coop_ctx = &coop_ctx;

    if (tracker_new(&tracker, &app_settings)) {
        // Check for updates on startup. The check itself is a quick network call; if a newer
        // version exists we stash its details and open the in-loop update modal, which drives
        // the download/extract/restart with a live progress bar (see the render loop).
        // --update forces the prompt regardless of the setting and of --disable-updater.
        if ((app_settings.check_for_updates && !g_disable_updater) || g_force_update_prompt) {
            char latest_version_str[64];
            char download_url[256];
            char release_page_url[256];
            if (check_for_updates(ADVANCELY_VERSION, latest_version_str, sizeof(latest_version_str), download_url,
                                  sizeof(download_url), release_page_url, sizeof(release_page_url),
                                  g_force_update_prompt)) {
                strncpy(g_latest_known_version, latest_version_str, sizeof(g_latest_known_version) - 1);
                g_latest_known_version[sizeof(g_latest_known_version) - 1] = '\0';

                // Stash what the in-loop update modal/worker will need.
                strncpy(g_update_worker.download_url, download_url, sizeof(g_update_worker.download_url) - 1);
                g_update_worker.download_url[sizeof(g_update_worker.download_url) - 1] = '\0';
                strncpy(g_pending_release_url, release_page_url, sizeof(g_pending_release_url) - 1);
                g_pending_release_url[sizeof(g_pending_release_url) - 1] = '\0';

                // Prompt text is rendered structurally by the modal; nothing downloads until
                // the user clicks "Update" there.
                SDL_SetAtomicInt(&g_update_worker.stage, UPDATE_STAGE_PROMPT);
                g_update_modal_should_open = true;
            }
        }

        // IPC CREATION

        log_message(LOG_INFO, "[IPC] Creating shared memory and mutex...\n");
#ifdef _WIN32
        // Create a named mutex for synchronization
        tracker->h_mutex = CreateMutexA(nullptr, FALSE, MUTEX_NAME);
        if (tracker->h_mutex == nullptr) {
            log_message(LOG_ERROR, "[IPC] Failed to create mutex: %s\n", SDL_GetError());

            // Free resources and exit
            tracker_free(&tracker, &app_settings);
            TTF_Quit();
            SDL_Quit();
            log_close();
            return EXIT_FAILURE;
        }

        // Create the shared memory file mapping
        tracker->h_map_file = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SharedData),
                                                 SHARED_MEM_NAME);
        if (tracker->h_map_file == nullptr) {
            log_message(LOG_ERROR, "[IPC] Failed to create file mapping object.\n");

            // Free resources and exit
            tracker_free(&tracker, &app_settings);
            TTF_Quit();
            SDL_Quit();
            log_close();
            return EXIT_FAILURE;
        }

        // Map the shared memory into this process's address space
        tracker->p_shared_data = (SharedData *) MapViewOfFile(tracker->h_map_file, FILE_MAP_ALL_ACCESS, 0, 0,
                                                              sizeof(SharedData));
        if (tracker->p_shared_data == nullptr) {
            log_message(LOG_ERROR, "[IPC] Could not map view of file.\n");

            // Free resources and exit
            tracker_free(&tracker, &app_settings);
            TTF_Quit();
            SDL_Quit();
            log_close();
            return EXIT_FAILURE;
        }
#else
        // Create/open a named semaphore (acting as a mutex)
        tracker->mutex = sem_open(MUTEX_NAME, O_CREAT, 0644, 1);
        if (tracker->mutex == SEM_FAILED) {
            log_message(LOG_ERROR, "[IPC] Failed to create semaphore.\n");

            // Free resources and exit
            tracker_free(&tracker, &app_settings);
            TTF_Quit();
            SDL_Quit();
            log_close();
            return EXIT_FAILURE;
        }

        // Create the shared memory object
        tracker->shm_fd = shm_open(SHARED_MEM_NAME, O_CREAT | O_RDWR, 0666);
        (void) ftruncate(tracker->shm_fd, sizeof(SharedData));

        // Map the shared memory object
        tracker->p_shared_data = (SharedData *) mmap(0, sizeof(SharedData), PROT_WRITE, MAP_SHARED, tracker->shm_fd, 0);
#endif

        // Initialize the shutdown flag
        tracker->p_shared_data->shutdown_requested = false;

        // Initialize ImGUI
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        (void) io;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard; // Enable Keyboard Controls
        static char imgui_ini_path[MAX_PATH_LENGTH];
        get_loose_file_path("imgui.ini", imgui_ini_path, sizeof(imgui_ini_path));
        io.IniFilename = imgui_ini_path;

        // Ctrl+Tab selects the next goal in the template editor, so ImGui's own window switcher
        // must not claim the same combination and pop up over it.
        if (ImGuiContext *imgui_context = ImGui::GetCurrentContext()) {
            imgui_context->ConfigNavWindowingKeyNext = 0;
            imgui_context->ConfigNavWindowingKeyPrev = 0;
        }

        ImGui::StyleColorsDark(); // Or ImGui::StyleColorsClassic()

        // Apply Custom UI Theme Colors
        ImGuiStyle &style = ImGui::GetStyle();
        style.Colors[ImGuiCol_Text] = ImVec4((float) app_settings.ui_text_color.r / 255.f,
                                             (float) app_settings.ui_text_color.g / 255.f,
                                             (float) app_settings.ui_text_color.b / 255.f,
                                             (float) app_settings.ui_text_color.a / 255.f);
        style.Colors[ImGuiCol_WindowBg] = ImVec4((float) app_settings.ui_window_bg_color.r / 255.f,
                                                 (float) app_settings.ui_window_bg_color.g / 255.f,
                                                 (float) app_settings.ui_window_bg_color.b / 255.f,
                                                 (float) app_settings.ui_window_bg_color.a / 255.f);
        style.Colors[ImGuiCol_FrameBg] = ImVec4((float) app_settings.ui_frame_bg_color.r / 255.f,
                                                (float) app_settings.ui_frame_bg_color.g / 255.f,
                                                (float) app_settings.ui_frame_bg_color.b / 255.f,
                                                (float) app_settings.ui_frame_bg_color.a / 255.f);
        style.Colors[ImGuiCol_FrameBgHovered] = ImVec4((float) app_settings.ui_frame_bg_hovered_color.r / 255.f,
                                                       (float) app_settings.ui_frame_bg_hovered_color.g / 255.f,
                                                       (float) app_settings.ui_frame_bg_hovered_color.b / 255.f,
                                                       (float) app_settings.ui_frame_bg_hovered_color.a / 255.f);
        style.Colors[ImGuiCol_FrameBgActive] = ImVec4((float) app_settings.ui_frame_bg_active_color.r / 255.f,
                                                      (float) app_settings.ui_frame_bg_active_color.g / 255.f,
                                                      (float) app_settings.ui_frame_bg_active_color.b / 255.f,
                                                      (float) app_settings.ui_frame_bg_active_color.a / 255.f);
        style.Colors[ImGuiCol_TitleBgActive] = ImVec4((float) app_settings.ui_title_bg_active_color.r / 255.f,
                                                      (float) app_settings.ui_title_bg_active_color.g / 255.f,
                                                      (float) app_settings.ui_title_bg_active_color.b / 255.f,
                                                      (float) app_settings.ui_title_bg_active_color.a / 255.f);
        style.Colors[ImGuiCol_Button] = ImVec4((float) app_settings.ui_button_color.r / 255.f,
                                               (float) app_settings.ui_button_color.g / 255.f,
                                               (float) app_settings.ui_button_color.b / 255.f,
                                               (float) app_settings.ui_button_color.a / 255.f);
        style.Colors[ImGuiCol_ButtonHovered] = ImVec4((float) app_settings.ui_button_hovered_color.r / 255.f,
                                                      (float) app_settings.ui_button_hovered_color.g / 255.f,
                                                      (float) app_settings.ui_button_hovered_color.b / 255.f,
                                                      (float) app_settings.ui_button_hovered_color.a / 255.f);
        style.Colors[ImGuiCol_ButtonActive] = ImVec4((float) app_settings.ui_button_active_color.r / 255.f,
                                                     (float) app_settings.ui_button_active_color.g / 255.f,
                                                     (float) app_settings.ui_button_active_color.b / 255.f,
                                                     (float) app_settings.ui_button_active_color.a / 255.f);
        style.Colors[ImGuiCol_Header] = ImVec4((float) app_settings.ui_header_color.r / 255.f,
                                               (float) app_settings.ui_header_color.g / 255.f,
                                               (float) app_settings.ui_header_color.b / 255.f,
                                               (float) app_settings.ui_header_color.a / 255.f);
        style.Colors[ImGuiCol_HeaderHovered] = ImVec4((float) app_settings.ui_header_hovered_color.r / 255.f,
                                                      (float) app_settings.ui_header_hovered_color.g / 255.f,
                                                      (float) app_settings.ui_header_hovered_color.b / 255.f,
                                                      (float) app_settings.ui_header_hovered_color.a / 255.f);
        style.Colors[ImGuiCol_HeaderActive] = ImVec4((float) app_settings.ui_header_active_color.r / 255.f,
                                                     (float) app_settings.ui_header_active_color.g / 255.f,
                                                     (float) app_settings.ui_header_active_color.b / 255.f,
                                                     (float) app_settings.ui_header_active_color.a / 255.f);
        style.Colors[ImGuiCol_CheckMark] = ImVec4((float) app_settings.ui_check_mark_color.r / 255.f,
                                                  (float) app_settings.ui_check_mark_color.g / 255.f,
                                                  (float) app_settings.ui_check_mark_color.b / 255.f,
                                                  (float) app_settings.ui_check_mark_color.a / 255.f);

        // Setup Platform/Renderer backends
        ImGui_ImplSDL3_InitForSDLRenderer(tracker->window, tracker->renderer);
        ImGui_ImplSDLRenderer3_Init(tracker->renderer);

        // Skin face cache for coop player indicators. Pre-warms Notch fallback.
        skin_cache_init(tracker->renderer);

        // Load the logo texture once at statup
        char logo_path[MAX_PATH_LENGTH];
        snprintf(logo_path, sizeof(logo_path), "%s%s", get_application_dir(), ADVANCELY_LOGO_PATH);
        if (path_exists(logo_path)) {
            g_logo_texture = IMG_LoadTexture(tracker->renderer, logo_path);
            if (g_logo_texture == nullptr) {
                log_message(LOG_ERROR, "[MAIN] Failed to load logo texture: %s\n", SDL_GetError());
            }
        } else {
            log_message(LOG_ERROR, "[MAIN] Could not find logo texture at %s\n", logo_path);
        }

        // 1. Load the UI Font (replaces Roboto).
        // The first font loaded becomes the default for ImGui. We also get a pointer to it.
        char ui_font_path[MAX_PATH_LENGTH];
        snprintf(ui_font_path, sizeof(ui_font_path), "%s/fonts/%s", get_resources_path(), app_settings.ui_font_name);
        if (path_exists(ui_font_path)) {
            tracker->roboto_font = io.Fonts->AddFontFromFileTTF(ui_font_path, app_settings.ui_font_size);
        } else {
            // Fallback to default if user-selected font is not found
            snprintf(ui_font_path, sizeof(ui_font_path), "%s/fonts/%s", get_resources_path(), DEFAULT_UI_FONT);
            if (!path_exists(ui_font_path)) {
                // Seeding into the writable data dir never ran or failed. The shipped copy in the
                // install/bundle directory is always present, so use it rather than starting
                // without a font at all.
                snprintf(ui_font_path, sizeof(ui_font_path), "%s/fonts/%s", get_application_dir(), DEFAULT_UI_FONT);
            }
            tracker->roboto_font = io.Fonts->AddFontFromFileTTF(ui_font_path, DEFAULT_UI_FONT_SIZE);
            log_message(LOG_ERROR, "[MAIN] UI Font '%s' not found. Falling back to default.\n",
                        app_settings.ui_font_name);
        }

        // 2. Load the Tracker Font (replaces Minecraft) as a secondary font.
        char tracker_font_path[MAX_PATH_LENGTH];
        snprintf(tracker_font_path, sizeof(tracker_font_path), "%s/fonts/%s", get_resources_path(),
                 app_settings.tracker_font_name);
        if (path_exists(tracker_font_path)) {
            tracker->tracker_font = io.Fonts->AddFontFromFileTTF(tracker_font_path, app_settings.tracker_font_size);
        } else {
            // Fallback to default if user-selected font is not found
            snprintf(tracker_font_path, sizeof(tracker_font_path), "%s/fonts/%s", get_resources_path(),
                     DEFAULT_TRACKER_FONT);
            if (!path_exists(tracker_font_path)) {
                // See the UI font above: fall back to the shipped copy if seeding did not happen.
                snprintf(tracker_font_path, sizeof(tracker_font_path), "%s/fonts/%s", get_application_dir(),
                         DEFAULT_TRACKER_FONT);
            }
            tracker->tracker_font = io.Fonts->AddFontFromFileTTF(tracker_font_path, DEFAULT_TRACKER_FONT_SIZE);
            log_message(LOG_ERROR, "[MAIN] Tracker Font '%s' not found. Falling back to default.\n",
                        app_settings.tracker_font_name);
        }

        // After the tracker is initialized, its saves_path is populated based on the loaded settings.
        // Check if this resolved path is actually valid. If not, set the reason for forcing
        // the settings window to open. We exclude instance tracking because it's expected
        // to fail if no game is running.
        if (!path_exists(tracker->saves_path)) {
            if (app_settings.path_mode == PATH_MODE_AUTO) {
                log_message(LOG_ERROR, "[MAIN] Auto-detected saves path is invalid. Forcing settings open.\n");
                g_force_open_reason = FORCE_OPEN_AUTO_FAIL;
            } else if (app_settings.path_mode == PATH_MODE_MANUAL) {
                log_message(LOG_ERROR, "[MAIN] Manual saves path is invalid. Forcing settings open.\n");
                g_force_open_reason = FORCE_OPEN_MANUAL_FAIL;
            }
        }

        // First-run account setup: if no UUID is configured, prompt the user
        if (g_force_open_reason == FORCE_OPEN_NONE && app_settings.local_player.uuid[0] == '\0') {
            log_message(LOG_INFO, "[MAIN] No account configured. Prompting Account tab setup.\n");
            g_force_open_reason = FORCE_OPEN_ACCOUNT_SETUP;
        }

        dmon_init();
        dmon_initialized = true;
        SDL_SetAtomicInt(&g_needs_update, 1);
        SDL_SetAtomicInt(&g_settings_changed, 0);
        SDL_SetAtomicInt(&g_game_data_changed, 1);
        SDL_SetAtomicInt(&g_apply_button_clicked, 0);
        SDL_SetAtomicInt(&g_templates_changed, 0);
        SDL_SetAtomicInt(&g_template_preview_changed, 0);

        // HARDCODED SETTINGS DIRECTORY WATCHER
        // We only watch the default config directory if we are NOT using a custom file.
        // If using a custom file, dmon might not be able to watch it if it's outside the project structure easily,
        // or we need to derive the directory from the custom path.
        char dmon_config_path[MAX_PATH_LENGTH];
        if (g_custom_settings_path[0] == '\0') {
            log_message(LOG_INFO, "[DMON - MAIN] Watching config directory: resources/config/\n");
            snprintf(dmon_config_path, sizeof(dmon_config_path), "%s%s", get_resources_path(), "/config/");
            dmon_watch(dmon_config_path, settings_watch_callback, 0, nullptr);
        } else {
            // Extract the directory from the custom settings path
            char custom_dir[MAX_PATH_LENGTH];
            strncpy(custom_dir, g_custom_settings_path, MAX_PATH_LENGTH - 1);
            custom_dir[MAX_PATH_LENGTH - 1] = '\0';

            // Find the last separator to isolate the directory
            char *last_sep = strrchr(custom_dir, '/');
            if (!last_sep) last_sep = strrchr(custom_dir, '\\');

            if (last_sep) {
                *last_sep = '\0'; // Null-terminate to get the directory path
                log_message(LOG_INFO, "[DMON - MAIN] Watching custom config directory: %s\n", custom_dir);
                dmon_watch(custom_dir, settings_watch_callback, 0, nullptr);
            } else {
                // If no separator, the file is in the current working directory
                log_message(
                    LOG_INFO,
                    "[DMON - MAIN] Custom settings path has no directory separator. Watching current directory.\n");
                dmon_watch(".", settings_watch_callback, 0, nullptr);
            }
        }


        // Watch saves directory and store the watcher ID, ONLY if the path is valid
        if (path_exists(tracker->saves_path)) {
            if (strlen(tracker->saves_path) > 0) {
                log_message(LOG_INFO, "[DMON - MAIN] Watching saves directory: %s\n", tracker->saves_path);

                // Watch saves directory and monitor child directories
                saves_watcher_id = dmon_watch(tracker->saves_path, global_watch_callback, DMON_WATCHFLAGS_RECURSIVE,
                                              &app_settings);
            } else {
                log_message(LOG_ERROR, "[DMON - MAIN] Failed to watch saves directory as it's empty: %s\n",
                            tracker->saves_path);
            }
        } else {
            log_message(LOG_ERROR, "[DMON - MAIN] Saves path is invalid. File watcher not started.\n");
        }

        bool is_running = true;
        bool settings_opened = false;
        Uint32 last_frame_time = SDL_GetTicks();
        float frame_target_time = 1000.0f / app_settings.fps;

        profiler_init(is_profiling, profile_interval);

        // The instance scan runs off the frame loop from here on. Enabled per frame from the
        // active path mode, so it idles instead of scanning under the other modes.
        instance_poller_set_enabled(app_settings.path_mode == PATH_MODE_INSTANCE);
        instance_poller_start();

        // Co-op template mismatch popup state
        bool coop_template_mismatch = false;
        char coop_mismatch_msg[512] = {};

        // Set when Apply changed an overlay setting while the overlay runs as a separate process.
        // The tracker can't restart a process it doesn't own, so the user has to do it by hand.
        bool external_overlay_warning = false;
        char external_overlay_warning_msg[768] = {};

        // A settings Apply only ASKS the old overlay to close; the replacement is spawned once the
        // process is observed to be gone. Blocking the frame loop on the teardown of a large
        // template froze the tracker for seconds and, on a timeout, raced the single-overlay guard.
        bool overlay_restart_pending = false;
        Uint64 overlay_restart_deadline = 0;
        // The width the user just applied, captured before the settings reload can overwrite
        // app_settings.overlay_window with the (stale) on-disk copy the tracker never writes.
        int overlay_applied_width = 0;

        // Track previous coop state for detecting disconnects
        CoopNetState prev_coop_state = COOP_NET_IDLE;

        // Start a timer if test mode is enabled
        Uint32 test_mode_start_time = 0;
        if (is_test_mode) {
            log_message(LOG_INFO, "[MAIN] Test mode enabled. Application will shut down in 5 seconds.\n");
            test_mode_start_time = SDL_GetTicks();
        }

        // Launch overlay if enabled, unless one is already running as its own process (--overlay)
        if (app_settings.enable_overlay && external_overlay_attached(tracker)) {
            log_message(LOG_INFO,
                        "[MAIN] Overlay enabled in settings, but an overlay is already running as a separate "
                        "process. Not launching a second one.\n");
        } else if (app_settings.enable_overlay) {
            log_message(LOG_INFO, "[MAIN] Overlay enabled in settings. Launching on startup.\n");
            spawn_overlay_process(tracker);
        }

        // Unified MAIN TRACKER LOOP -------------------------------------------------
        while (is_running) {
            profiler_frame_begin();

            // Check for timed shutdown in test mode
            if (is_test_mode) {
                if (SDL_GetTicks() - test_mode_start_time >= 5000) {
                    log_message(LOG_INFO, "[MAIN] Test mode 5-second timer elapsed. Shutting down.\n");
                    is_running = false;
                    continue; // Exit the loop gracefully
                }
            }
            // Force settings window open if the path was invalid on startup
            if (g_force_open_reason != FORCE_OPEN_NONE) {
                settings_opened = true;
            }

            Uint32 current_time = SDL_GetTicks();
            float deltaTime = (float) (current_time - last_frame_time) / 1000.0f;
            last_frame_time = current_time;

            // Cap deltaTime to prevent massive jumps after a long frame (e.g., during file loading).
            // A cap of 0.1f means the game will never simulate more than 1/10th of a second,
            // regardless of how long the freeze was. This turns a stutter into a smooth slowdown.
            const float MAX_DELTATIME = 0.1f; // frame_target_time * 4.0f; -> 15 fps on 60 fps
            if (deltaTime > MAX_DELTATIME) {
                deltaTime = MAX_DELTATIME;
            }

            // --- Per-Frame Logic ---

            // Check if overlay process has terminated
            if (app_settings.enable_overlay || overlay_restart_pending) {
                // Only check if the overlay should be active
                bool overlay_has_terminated = false;
                int overlay_exit_code = 0;
#ifdef _WIN32
                if (tracker->overlay_process_info.hProcess != nullptr) {
                    // GetExitCodeProcess returns STILL_ACTIVE if the process is running.
                    // If it returns anything else, the process has terminated.
                    DWORD exitCode;
                    if (GetExitCodeProcess(tracker->overlay_process_info.hProcess, &exitCode) && exitCode !=
                        STILL_ACTIVE) {
                        overlay_has_terminated = true;
                        overlay_exit_code = (int) exitCode;
                        CloseHandle(tracker->overlay_process_info.hProcess); // Clean up handles
                        CloseHandle(tracker->overlay_process_info.hThread);
                        memset(&tracker->overlay_process_info, 0, sizeof(tracker->overlay_process_info));
                    }
                }
#else // For Linux/macOS
                if (tracker->overlay_pid > 0) {
                    int status;
                    // waitpid with WNOHANG is a non-blocking check.
                    // It returns the PID of the exited child, 0 if it's still running, or -1 on error.
                    if (waitpid(tracker->overlay_pid, &status, WNOHANG) == tracker->overlay_pid) {
                        overlay_has_terminated = true;
                        // A signalled death is a failed overlay just as much as a nonzero return is.
                        overlay_exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : EXIT_FAILURE;
                        tracker->overlay_pid = 0; // Clear the PID
                    }
                }
#endif

                if (overlay_has_terminated && overlay_restart_pending) {
                    // Expected: this is the overlay we asked to close so the replacement can pick up
                    // the new settings. The respawn happens in the restart block below.
                    overlay_has_terminated = false;
                }

                if (overlay_has_terminated && overlay_exit_code != 0) {
                    // Only a clean exit means the user closed the overlay window. Every other code is
                    // an overlay that failed to start or died on its own (the instance guard, a failed
                    // init, a crash), and following it down would look like Advancely crashing.
                    overlay_has_terminated = false;
                    log_message(LOG_ERROR, "[MAIN] Overlay process exited with code %d. "
                                "Keeping the tracker running without an overlay.\n", overlay_exit_code);
                    snprintf(external_overlay_warning_msg, sizeof(external_overlay_warning_msg),
                             "The overlay closed unexpectedly (exit code %d), so Advancely is running "
                             "without one.\n\n"
                             "The usual cause is a second overlay window still being open, including one "
                             "started by hand with the --overlay flag, because only one overlay can run at "
                             "a time. Close any other overlay and press 'Apply' again.\n\n"
                             "advancely_overlay_log.txt%s%s%s says why it exited.",
                             overlay_exit_code,
                             get_logs_display_path()[0] != '\0' ? " (in " : "",
                             get_logs_display_path(),
                             get_logs_display_path()[0] != '\0' ? ")" : "");
                    external_overlay_warning = true;
                }

                if (overlay_has_terminated) {
                    log_message(LOG_INFO, "[MAIN] Overlay process terminated. Shutting down tracker.\n");
                    // Mirror the tracker window's close-button popup logic so the user
                    // can't accidentally drop an active lobby or unsaved changes by
                    // closing the overlay window. If the user cancels the popup the
                    // tracker keeps running without an overlay; they can re-enable it
                    // from settings.
                    CoopNetState ov_quit_state = g_coop_ctx ? coop_net_get_state(g_coop_ctx) : COOP_NET_IDLE;
                    bool ov_lobby_active = (ov_quit_state == COOP_NET_LISTENING ||
                                            ov_quit_state == COOP_NET_CONNECTED ||
                                            ov_quit_state == COOP_NET_CONNECTING);
                    if (tracker && (tracker->settings_has_unsaved_changes ||
                                    tracker->template_editor_has_unsaved_changes ||
                                    ov_lobby_active)) {
                        tracker->quit_requested = true;
                    } else {
                        is_running = false; // Signal the tracker's main loop to shut down
                    }
                }
            }

            // Finish a pending overlay restart. Driven by the old process actually being gone, which
            // the block above detects exactly, so no healthy restart waits on a timer.
            if (overlay_restart_pending) {
                bool old_overlay_gone;
#ifdef _WIN32
                old_overlay_gone = tracker->overlay_process_info.hProcess == nullptr;
#else
                old_overlay_gone = tracker->overlay_pid <= 0;
#endif
                // Backstop for an overlay that has stopped responding, and the only place a wall
                // clock is involved: a hung process produces no event to wait for.
                if (!old_overlay_gone && SDL_GetTicks() >= overlay_restart_deadline) {
                    log_message(LOG_INFO, "[MAIN] Overlay shutdown timed out. Forcing termination.\n");
#ifdef _WIN32
                    TerminateProcess(tracker->overlay_process_info.hProcess, 0);
                    // TerminateProcess is asynchronous, so wait for the process to actually die before
                    // spawning the replacement. Being signaled still doesn't prove the kernel has
                    // released OVERLAY_INSTANCE_MUTEX_NAME, which is why the new overlay retries the
                    // guard rather than exiting as a duplicate on its first look.
                    WaitForSingleObject(tracker->overlay_process_info.hProcess, OVERLAY_SHUTDOWN_TIMEOUT_MS);
                    CloseHandle(tracker->overlay_process_info.hProcess);
                    CloseHandle(tracker->overlay_process_info.hThread);
                    memset(&tracker->overlay_process_info, 0, sizeof(tracker->overlay_process_info));
#else
                    int status;
                    kill(tracker->overlay_pid, SIGKILL);
                    waitpid(tracker->overlay_pid, &status, 0); // Clean up zombie
                    tracker->overlay_pid = 0;
#endif
                    old_overlay_gone = true;
                }

                if (old_overlay_gone) {
                    overlay_restart_pending = false;

                    // Reset the shutdown flag so the NEW process doesn't immediately exit
                    if (tracker->p_shared_data) {
#ifdef _WIN32
                        WaitForSingleObject(tracker->h_mutex, 100);
                        tracker->p_shared_data->shutdown_requested = false;
                        ReleaseMutex(tracker->h_mutex);
#else
                        sem_wait(tracker->mutex);
                        tracker->p_shared_data->shutdown_requested = false;
                        sem_post(tracker->mutex);
#endif
                    }

                    // The overlay's exit-save just wrote its actual SDL window geometry.
                    // The width there does NOT reflect a width change made via the
                    // settings dialog (we never push width into the overlay process),
                    // so rewrite just the width subkey using the tracker's authoritative
                    // value before the new overlay process starts.
                    // app_settings already holds this width, so the write is ours alone and the
                    // dmon watcher would only cost a redundant full reinit.
                    if (overlay_applied_width > 0) {
                        app_settings.overlay_window.w = overlay_applied_width;
                        SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
                        settings_save_overlay_width_only(overlay_applied_width);
                        overlay_applied_width = 0;
                    }

                    if (app_settings.enable_overlay) {
                        log_message(LOG_INFO, "[MAIN] Starting overlay process with new settings.\n");
                        spawn_overlay_process(tracker);
                    } else {
                        log_message(LOG_INFO, "[MAIN] Overlay remains disabled as per new settings.\n");
                    }
                }
            }

            // Increment the time since the last update every frame
            tracker->time_since_last_update += deltaTime;
            // Stamp host timer into template_data so broadcasts carry it to receivers
            if (tracker->template_data)
                tracker->template_data->host_time_since_last_update = tracker->time_since_last_update;
            // Pick up the active instance scan, which runs on the poller thread because walking the
            // process table and reading each Java process's command line costs 12-22 ms and dropped a
            // frame every time it ran here. All that is left per frame is claiming a finished result.
            PROFILE_BEGIN(instance_poll, "instance_poll");
            instance_poller_set_enabled(app_settings.path_mode == PATH_MODE_INSTANCE);
            if (app_settings.path_mode == PATH_MODE_INSTANCE) {
                char detected_path[MAX_PATH_LENGTH];
                // An empty path means the scan found no instance, which is not a switch: keep
                // watching the current folder rather than dropping it every time Minecraft closes.
                if (instance_poller_take_result(detected_path, MAX_PATH_LENGTH) &&
                    detected_path[0] != '\0' &&
                    strcmp(detected_path, tracker->saves_path) != 0) {
                    log_message(LOG_INFO, "[MAIN] Active instance switch detected.\nOld: %s\nNew: %s\n",
                                tracker->saves_path, detected_path);

                    // Trigger the existing settings-changed workflow.
                    // This safely de-inits dmon, re-inits paths, and reloads the template.
                    SDL_SetAtomicInt(&g_settings_changed, 1);
                }
            }
            PROFILE_END(instance_poll);

            // Mirror the current bindings to the OS before polling. Diff-based, so this is a
            // handful of comparisons on the frames where nothing changed.
            PROFILE_BEGIN(hotkeys_apply, "global_hotkeys_apply");
            global_hotkeys_apply(&app_settings, tracker->template_data);
            PROFILE_END(hotkeys_apply);

            PROFILE_BEGIN(events, "handle_global_events");
            handle_global_events(tracker, nullptr, &app_settings, &is_running, &settings_opened, &deltaTime);
            PROFILE_END(events);

            // Tick co-op networking (lightweight per-frame check)
            PROFILE_BEGIN(coop_tick, "coop_net_tick");
            coop_net_tick(&coop_ctx);
            PROFILE_END(coop_tick);

            // Detect coop disconnection (kicked, host shutdown, connection lost)
            // and apply settings to trigger a proper reload
            CoopNetState cur_coop_state = g_coop_ctx ? coop_net_get_state(g_coop_ctx) : COOP_NET_IDLE;
            if (prev_coop_state == COOP_NET_CONNECTED && cur_coop_state == COOP_NET_DISCONNECTED) {
                log_message(LOG_INFO, "[COOP] Disconnection detected — applying settings for reload.\n");
                // Refresh template/file watcher (g_settings_changed) but do NOT
                // restart the overlay (g_apply_button_clicked): a coop event
                // doesn't change any overlay-bound geometry/settings, so killing
                // and respawning the process is a wasteful flicker for streamers.
                SDL_SetAtomicInt(&g_settings_changed, 1);
            }
            prev_coop_state = cur_coop_state;

            // --- Co-op: sync lobby player list to coop_players roster ---
            // When players join, leave, or get kicked, the lobby list changes.
            // Host needs it so tracker_update_coop_merged() can find each player's
            // files by UUID. Receivers need it so the player dropdown reflects the
            // current lobby (otherwise coop_players only has whatever was loaded
            // from settings.json at startup).
            CoopNetState lobby_sync_state = g_coop_ctx ? coop_net_get_state(g_coop_ctx) : COOP_NET_IDLE;
            bool lobby_sync_eligible = (app_settings.network_mode == NETWORK_HOST &&
                                        lobby_sync_state == COOP_NET_LISTENING) ||
                                       (app_settings.network_mode == NETWORK_RECEIVER &&
                                        lobby_sync_state == COOP_NET_CONNECTED);
            if (lobby_sync_eligible && g_coop_ctx && coop_net_lobby_changed(g_coop_ctx)) {
                CoopLobbyPlayer lobby[COOP_MAX_LOBBY];
                int lobby_count = coop_net_get_lobby_players(g_coop_ctx, lobby, COOP_MAX_LOBBY);

                // Rebuild coop_players roster from lobby list.
                // Host is always index 0 (marked is_host in the lobby list).
                app_settings.coop_player_count = 0;
                int host_idx = -1;
                for (int i = 0; i < lobby_count; i++) {
                    if (lobby[i].is_host) {
                        host_idx = i;
                        break;
                    }
                }

                // Slot 0: host
                if (host_idx >= 0) {
                    CoopPlayer *p = &app_settings.coop_players[0];
                    strncpy(p->username, lobby[host_idx].username, sizeof(p->username) - 1);
                    p->username[sizeof(p->username) - 1] = '\0';
                    strncpy(p->uuid, lobby[host_idx].uuid, sizeof(p->uuid) - 1);
                    p->uuid[sizeof(p->uuid) - 1] = '\0';
                    strncpy(p->display_name, lobby[host_idx].display_name, sizeof(p->display_name) - 1);
                    p->display_name[sizeof(p->display_name) - 1] = '\0';
                    app_settings.coop_player_count = 1;
                }

                // Remaining slots: other players (in lobby order, skipping host)
                for (int i = 0; i < lobby_count && app_settings.coop_player_count < MAX_COOP_PLAYERS; i++) {
                    if (i == host_idx) continue;
                    CoopPlayer *p = &app_settings.coop_players[app_settings.coop_player_count];
                    strncpy(p->username, lobby[i].username, sizeof(p->username) - 1);
                    p->username[sizeof(p->username) - 1] = '\0';
                    strncpy(p->uuid, lobby[i].uuid, sizeof(p->uuid) - 1);
                    p->uuid[sizeof(p->uuid) - 1] = '\0';
                    strncpy(p->display_name, lobby[i].display_name, sizeof(p->display_name) - 1);
                    p->display_name[sizeof(p->display_name) - 1] = '\0';
                    app_settings.coop_player_count++;
                }

                log_message(LOG_INFO, "[COOP] Synced lobby to roster: %d player(s).\n",
                            app_settings.coop_player_count);

                // Remove UUID entries from settings.json that no longer belong to
                // any player in the current roster so stale progress doesn't linger.
                settings_prune_stale_coop_progress(&app_settings);

                // Roster changed — slot N may now hold a different player, so
                // drop the cached per-player snapshots. (The following
                // g_settings_changed=1 would clear them via tracker_reinit_template
                // anyway, but clearing explicitly keeps the intent local.)
                tracker_clear_coop_snapshot_cache(tracker);

                // Only the host needs to re-read player files when the roster
                // changes (coop merge resolves progress by UUID). Receivers
                // just need the updated roster in app_settings; the next
                // render frame picks it up via the player dropdown.
                // Do NOT restart the overlay (no g_apply_button_clicked): a
                // lobby join/leave doesn't change any overlay-bound setting,
                // so the process restart would just flicker the stream for
                // no benefit. The settings_changed handler re-reads player
                // files and the overlay picks up the new state via shared
                // memory in its next frame.
                if (app_settings.network_mode == NETWORK_HOST) {
                    SDL_SetAtomicInt(&g_settings_changed, 1);
                }
            }

            // Close immediately if app not running
            if (!is_running) break;

            // Overlay Restart Logic (triggered ONLY by Apply button)
            if (SDL_SetAtomicInt(&g_apply_button_clicked, 0) == 1) {
                log_message(LOG_INFO, "[MAIN] 'Apply Settings' clicked. Re-initializing overlay process.\n");

                // settings_save() deliberately never writes overlay_window (the overlay process owns
                // it), so the settings reload further down puts the on-disk width back over the one
                // just applied. Capture it here and write it out right before the overlay starts.
                overlay_applied_width = app_settings.overlay_window.w;

                // First, check if an overlay process is currently running.
                bool overlay_is_running = false;
#ifdef _WIN32
                overlay_is_running = tracker->overlay_process_info.hProcess != nullptr;
#else
                overlay_is_running = tracker->overlay_pid > 0;
#endif

                // An overlay the user started by hand with --overlay isn't ours to restart or to
                // close: it's a detached process, so shutting it down wouldn't bring the tracker
                // window with it and re-spawning would just stack a second overlay on top. Leave
                // it running and tell the user to bounce it themselves. This is the Waywall case,
                // where the overlay has to be its own process to be captured into the game.
                const bool external_overlay = !overlay_is_running && overlay_instance_is_held();
                if (external_overlay) {
                    log_message(LOG_INFO,
                                "[MAIN] Overlay settings changed while the overlay runs as a separate process. "
                                "Leaving it untouched; the user has to restart it manually.\n");
                    if (app_settings.enable_overlay) {
                        snprintf(external_overlay_warning_msg, sizeof(external_overlay_warning_msg),
                                 "The overlay is running as its own process, so Advancely can't restart it.\n\n"
                                 "The settings you just applied are only read when the overlay starts up. "
                                 "To apply them, close the overlay window yourself and launch it again with "
                                 "the --overlay flag.\n\n"
                                 "Closing the overlay window will NOT close Advancely while it runs detached.");
                    } else {
                        snprintf(external_overlay_warning_msg, sizeof(external_overlay_warning_msg),
                                 "The overlay is now disabled in the settings, but the overlay currently on "
                                 "screen is running as its own process and Advancely can't close it.\n\n"
                                 "Close the overlay window yourself. Doing so will NOT close Advancely while "
                                 "it runs detached.");
                    }
                    external_overlay_warning = true;
                }

                // Graceful shutdown sequence. Only the request is made here; the replacement is
                // spawned by the restart block once the old process is observed to have exited.
                if (overlay_is_running) {
                    log_message(LOG_INFO, "[MAIN] Requesting graceful shutdown of overlay...\n");

                    if (tracker->p_shared_data) {
#ifdef _WIN32
                        WaitForSingleObject(tracker->h_mutex, 100);
                        tracker->p_shared_data->shutdown_requested = true;
                        ReleaseMutex(tracker->h_mutex);
#else
                        sem_wait(tracker->mutex);
                        tracker->p_shared_data->shutdown_requested = true;
                        sem_post(tracker->mutex);
#endif
                    }

                    overlay_restart_pending = true;
                    overlay_restart_deadline = SDL_GetTicks() + OVERLAY_SHUTDOWN_TIMEOUT_MS;
                } else {
                    // Nothing of ours is on screen, so there is nothing to wait for. Clearing the
                    // pending flag matters when Apply is pressed twice and the first restart has
                    // already reaped the old process but not yet spawned its replacement.
                    overlay_restart_pending = false;

                    if (tracker->p_shared_data) {
#ifdef _WIN32
                        WaitForSingleObject(tracker->h_mutex, 100);
                        tracker->p_shared_data->shutdown_requested = false;
                        ReleaseMutex(tracker->h_mutex);
#else
                        sem_wait(tracker->mutex);
                        tracker->p_shared_data->shutdown_requested = false;
                        sem_post(tracker->mutex);
#endif
                    }

                    // Never spawn one next to an overlay that is already running detached.
                    if (app_settings.enable_overlay && !external_overlay) {
                        log_message(LOG_INFO, "[MAIN] Starting overlay process with new settings.\n");
                        if (overlay_applied_width > 0) {
                            SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
                            settings_save_overlay_width_only(overlay_applied_width);
                            overlay_applied_width = 0;
                        }
                        spawn_overlay_process(tracker);
                    }
                }
            }


            // The template editor changed its unsaved template while the Visual Layout Editor is open,
            // or dropped the preview again. Only the template data has to be rebuilt: paths, settings
            // and the file watchers are all unaffected, so this deliberately skips the heavy
            // g_settings_changed path below and just reparses.
            PROFILE_BEGIN(preview_reinit, "template_preview_reinit");
            if (SDL_SetAtomicInt(&g_template_preview_changed, 0) == 1) {
                tracker_reinit_template(tracker, &app_settings);
                // The rebuilt goals start out empty, so read the player's progress back into them.
                SDL_SetAtomicInt(&g_needs_update, 1);
            }
            PROFILE_END(preview_reinit);

            // Check if settings.json has been modified (by UI or external editor)
            // Single point of truth for tracker data, triggered by "Apply" button
            PROFILE_BEGIN(settings_reinit, "settings_changed_reinit");
            if (SDL_SetAtomicInt(&g_settings_changed, 0) == 1) {
                log_message(LOG_INFO, "[MAIN] Settings changed. Re-initializing template and file watcher.\n");

                // To prevent deadlocks, we must fully de-initialize and re-initialize the dmon watcher
                dmon_deinit();
                // IMPORTANT: AFTER dmon_deinit ALL OLD WATCHER IDS ARE INVALID
                // Reset them to a known empty state
                saves_watcher_id = {0};
                dmon_init();

                // Re-watch the config directory first
                dmon_watch(dmon_config_path, settings_watch_callback, 0, nullptr);

                // Preserve the coop_players roster across reload — it's runtime state
                // managed by the lobby sync, not saved to disk.
                int saved_coop_player_count = app_settings.coop_player_count;
                CoopPlayer saved_coop_players[MAX_COOP_PLAYERS];
                memcpy(saved_coop_players, app_settings.coop_players, sizeof(saved_coop_players));

                // Preserve host-synced goal merging rules across reload on receivers.
                // These are pushed from the host via TEMPLATE_SYNC and live in memory only —
                // settings_load would otherwise overwrite them with the receiver's own on-disk
                // values, causing host-only tooltips / restrictions to silently revert.
                CoopStatMerge saved_stat_merge = app_settings.coop_stat_merge;
                CoopStatCheckbox saved_stat_checkbox = app_settings.coop_stat_checkbox;
                CoopCustomGoalMode saved_custom_goal_mode = app_settings.coop_custom_goal_mode;

                // Reload settings from file to get the latest changes.
                settings_load(&app_settings);
                log_set_settings(&app_settings); // Update the logger with the new settings.

                // Restore the coop_players roster if a lobby is active.
                // The roster is runtime-managed by the lobby sync — settings_load
                // would overwrite it with the (stale/empty) on-disk copy.
                CoopNetState reload_net_state = coop_net_get_state(&coop_ctx);
                bool restore_roster = (app_settings.network_mode == NETWORK_HOST &&
                                       reload_net_state == COOP_NET_LISTENING) ||
                                      (app_settings.network_mode == NETWORK_RECEIVER &&
                                       reload_net_state == COOP_NET_CONNECTED);
                if (restore_roster) {
                    app_settings.coop_player_count = saved_coop_player_count;
                    memcpy(app_settings.coop_players, saved_coop_players, sizeof(saved_coop_players));
                }

                // Restore host-synced merge settings on receivers in an active lobby.
                if (app_settings.network_mode == NETWORK_RECEIVER &&
                    reload_net_state == COOP_NET_CONNECTED) {
                    app_settings.coop_stat_merge = saved_stat_merge;
                    app_settings.coop_stat_checkbox = saved_stat_checkbox;
                    app_settings.coop_custom_goal_mode = saved_custom_goal_mode;
                }

                // Co-op networking is now triggered by UI buttons (Start Lobby / Paste Room Code),
                // not by settings reload. Only stop networking if co-op was toggled off.
                if (!app_settings.coop_enabled) {
                    CoopNetState net_state = coop_net_get_state(&coop_ctx);
                    bool net_is_active = (net_state == COOP_NET_LISTENING || net_state == COOP_NET_CONNECTED
                                          || net_state == COOP_NET_CONNECTING);
                    if (net_is_active) {
                        coop_net_stop(&coop_ctx);
                        log_message(LOG_INFO, "[MAIN] Co-op disabled, networking stopped.\n");
                    }
                }

                // Update the tracker with the new paths and template data
                tracker_reinit_template(tracker, &app_settings);

                // Receivers: reinit rebuilt template_data from scratch and lost
                // the progress that was merged in from the host's cached snapshot.
                // Flag a re-apply so the next receiver-tick restores counts and
                // checkboxes without requiring a dropdown toggle.
                if (app_settings.network_mode == NETWORK_RECEIVER && g_coop_ctx &&
                    coop_net_get_state(g_coop_ctx) == COOP_NET_CONNECTED) {
                    tracker->coop_recv_resync_needed = 1;
                }

                // tracker_load_and_parse_data (called inside reinit) may write to
                // settings.json to sync template/hotkey data, which causes dmon to
                // immediately fire settings_watch_callback and set g_settings_changed=1
                // again, creating an infinite reinit loop. Swallow that spurious flag here.
                SDL_SetAtomicInt(&g_settings_changed, 0);

                // Start watching the new directory
                if (path_exists(tracker->saves_path)) {
                    if (strlen(tracker->saves_path) > 0) {
                        log_message(LOG_INFO, "[MAIN] Now watching new saves directory: %s\n", tracker->saves_path);

                        saves_watcher_id = dmon_watch(tracker->saves_path, global_watch_callback,
                                                      DMON_WATCHFLAGS_RECURSIVE,
                                                      &app_settings);
                        // Appsettings needed as userdata for fixed world mode
                    }
                }

                // Force a data update and apply non-critical changes
                SDL_SetAtomicInt(&g_needs_update, 1);
                frame_target_time = 1000.0f / app_settings.fps;
                SDL_SetWindowAlwaysOnTop(tracker->window, app_settings.tracker_always_on_top);
            }
            PROFILE_END(settings_reinit);

            // ---- Hermes live-update poll ----------------------------------------
            // Both stat and advancement events are applied directly to in-memory
            // state - no disk reads. The game files are only read when the game
            // saves and dmon fires a normal tracker_update(), which corrects and
            // confirms everything.
            // Paused in the Visual Layout Editor, whose map shows every goal incomplete; the overlay
            // catches up with the next full update.
            PROFILE_BEGIN(hermes_poll, "hermes_poll");
            if (settings_hermes_enabled(&app_settings) && tracker->hermes_active && !tracker->is_visual_layout_editing) {
                tracker_poll_hermes_log(tracker, &app_settings);

                // If in-memory state changed and no full update is already pending,
                // flush current state to the overlay via IPC this frame.
                if (tracker->hermes_wants_ipc_flush &&
                    SDL_GetAtomicInt(&g_needs_update) == 0) {
                    tracker->hermes_wants_ipc_flush = false;

                    tracker_update_title(tracker, &app_settings);

                    if (tracker->p_shared_data) {
#ifdef _WIN32
                        DWORD wait_result = WaitForSingleObject(tracker->h_mutex, 50);
                        if (wait_result == WAIT_OBJECT_0) {
#else
                            if (sem_wait(tracker->mutex) == 0) {
#endif
                            OverlayIPCHeader header;
                            // For receivers, show co-op sync label in overlay world name
                            if (!tracker_build_coop_sync_label(tracker, &app_settings,
                                                               header.world_name, MAX_PATH_LENGTH)) {
                                strncpy(header.world_name, tracker->world_name, MAX_PATH_LENGTH - 1);
                                header.world_name[MAX_PATH_LENGTH - 1] = '\0';
                            }
                            header.time_since_last_update = tracker->time_since_last_update;
                            fill_overlay_ipc_labels(&header, &app_settings);
                            fill_overlay_coop_state(&header, tracker, &app_settings);

                            char *buffer_head = tracker->p_shared_data->buffer;
                            memcpy(buffer_head, &header, sizeof(OverlayIPCHeader));
                            buffer_head += sizeof(OverlayIPCHeader);
                            size_t template_data_size = serialize_template_data(tracker->template_data, buffer_head);
                            tracker->p_shared_data->data_size = sizeof(OverlayIPCHeader) + template_data_size;
#ifdef _WIN32
                            ReleaseMutex(tracker->h_mutex);
#else
                            sem_post(tracker->mutex);
#endif
                        }
                    }

                    // Co-op Host: broadcast Hermes-updated state to receivers immediately.
                    // Use cached merged snapshot so receivers' "All Players" view is
                    // independent of the host's dropdown filter. Also broadcast per-
                    // player snapshots so receivers can switch dropdown views live.
                    if (app_settings.network_mode == NETWORK_HOST && g_coop_ctx &&
                        coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING &&
                        coop_net_get_client_count(g_coop_ctx) > 0) {
                        if (tracker->coop_merged_snapshot && tracker->coop_merged_snapshot_size > 0) {
                            coop_net_broadcast(g_coop_ctx, tracker->coop_merged_snapshot,
                                               tracker->coop_merged_snapshot_size);
                        } else {
                            char *broadcast_buf = (char *) malloc(4 * 1024 * 1024);
                            if (broadcast_buf) {
                                size_t broadcast_size = serialize_template_data(tracker->template_data, broadcast_buf);
                                if (broadcast_size > 0) {
                                    coop_net_broadcast(g_coop_ctx, broadcast_buf, broadcast_size);
                                }
                                free(broadcast_buf);
                            }
                        }

                        int pc = app_settings.coop_player_count;
                        int gn = tracker->coop_ghost_snapshot_count;
                        int total = pc + gn;
                        if (total > 0) {
                            char **pp_bufs = (char **) calloc(total, sizeof(char *));
                            size_t *pp_sizes = (size_t *) calloc(total, sizeof(size_t));
                            if (pp_bufs && pp_sizes) {
                                for (int pi = 0; pi < pc; pi++) {
                                    pp_bufs[pi] = tracker->coop_player_snapshots[pi];
                                    pp_sizes[pi] = tracker->coop_player_snapshot_sizes[pi];
                                }
                                for (int gi = 0; gi < gn; gi++) {
                                    pp_bufs[pc + gi] = tracker->coop_ghost_snapshots[gi];
                                    pp_sizes[pc + gi] = tracker->coop_ghost_snapshot_sizes[gi];
                                }
                                coop_net_broadcast_player_states(g_coop_ctx, pp_bufs, pp_sizes, total);
                            }
                            free(pp_bufs);
                            free(pp_sizes);
                        }
                    }
                }
            }
            PROFILE_END(hermes_poll);


            // --- Co-op Receiver: consume template sync from host ---
            PROFILE_BEGIN(coop_template_sync, "coop_template_sync");
            if (app_settings.network_mode == NETWORK_RECEIVER && g_coop_ctx &&
                coop_net_template_sync_ready(g_coop_ctx)) {
                char sync_json[1024];
                if (coop_net_get_template_sync(g_coop_ctx, sync_json, sizeof(sync_json))) {
                    cJSON *root = cJSON_Parse(sync_json);
                    if (root) {
                        cJSON *ver = cJSON_GetObjectItem(root, "version");
                        cJSON *cat = cJSON_GetObjectItem(root, "category");
                        cJSON *opt = cJSON_GetObjectItem(root, "optional_flag");
                        cJSON *sm = cJSON_GetObjectItem(root, "stat_merge");
                        cJSON *sc = cJSON_GetObjectItem(root, "stat_checkbox");
                        cJSON *cg = cJSON_GetObjectItem(root, "custom_goal_mode");
                        cJSON *th = cJSON_GetObjectItem(root, "template_hash");
                        cJSON *hm = cJSON_GetObjectItem(root, "using_hermes");

                        // Validate template match on join: version/category/flag must match
                        // and the goal structure hash must be identical.
                        bool mismatch = false;
                        const char *host_ver = (ver && ver->valuestring) ? ver->valuestring : "";
                        const char *host_cat = (cat && cat->valuestring) ? cat->valuestring : "";
                        const char *host_opt = (opt && opt->valuestring) ? opt->valuestring : "";

                        if (strcmp(app_settings.version_str, host_ver) != 0 ||
                            strcmp(app_settings.category, host_cat) != 0 ||
                            strcmp(app_settings.optional_flag, host_opt) != 0) {
                            // Template selection doesn't match — build a readable name for the popup
                            char host_name[384];
                            if (host_opt[0] != '\0')
                                snprintf(host_name, sizeof(host_name), "%s / %s / %s", host_ver, host_cat, host_opt);
                            else
                                snprintf(host_name, sizeof(host_name), "%s / %s", host_ver, host_cat);
                            char local_name[384];
                            if (app_settings.optional_flag[0] != '\0')
                                snprintf(local_name, sizeof(local_name), "%s / %s / %s",
                                         app_settings.version_str, app_settings.category, app_settings.optional_flag);
                            else
                                snprintf(local_name, sizeof(local_name), "%s / %s",
                                         app_settings.version_str, app_settings.category);
                            snprintf(coop_mismatch_msg, sizeof(coop_mismatch_msg),
                                     "Your template (%s) doesn't match the host's template (%s).\n\n"
                                     "Switch to the same template and try joining again.",
                                     local_name, host_name);
                            mismatch = true;
                        } else if (th && th->valuestring) {
                            // Same template selection — compare goal structure hashes
                            uint64_t local_hash = compute_template_goal_hash(app_settings.template_path);
                            char local_hash_str[20];
                            snprintf(local_hash_str, sizeof(local_hash_str), "%016llx",
                                     (unsigned long long) local_hash);
                            if (strcmp(local_hash_str, th->valuestring) != 0) {
                                snprintf(coop_mismatch_msg, sizeof(coop_mismatch_msg),
                                         "Your template has different goals than the host's template.\n\n"
                                         "The comparison ignores language files, icon paths, positions,\n"
                                         "decorations, and display settings. Only the goal structure matters\n"
                                         "(advancements, stats, unlocks, custom goals, multi-stage goals,\n"
                                         "counter goals, and their targets/criteria/linked goals).\n\n"
                                         "Make sure you have the exact same template file as the host\n"
                                         "and try joining again.");
                                mismatch = true;
                            }
                        }

                        // Check Hermes mismatch: if host uses Hermes, receiver must too
                        if (!mismatch && hm && cJSON_IsBool(hm)) {
                            bool host_hermes = cJSON_IsTrue(hm);
                            if (host_hermes && !settings_hermes_enabled(&app_settings)) {
                                snprintf(coop_mismatch_msg, sizeof(coop_mismatch_msg),
                                         "The host is using the Hermes Mod (Live Tracking), but you don't "
                                         "have it enabled.\n\n"
                                         "Enable 'Using Hermes Mod (Live Tracking)' in the Paths & Templates "
                                         "tab and try joining again.");
                                mismatch = true;
                            } else if (!host_hermes && settings_hermes_enabled(&app_settings)) {
                                snprintf(coop_mismatch_msg, sizeof(coop_mismatch_msg),
                                         "You have the Hermes Mod enabled, but the host is not using it.\n\n"
                                         "Disable 'Using Hermes Mod (Live Tracking)' in the Paths & Templates "
                                         "tab and try joining again.");
                                mismatch = true;
                            }
                        }

                        if (mismatch) {
                            log_message(LOG_INFO, "[COOP] Template mismatch with host. Disconnecting.\n");
                            coop_template_mismatch = true;
                            coop_net_disconnect_with_reason(g_coop_ctx, "Template mismatch");
                        } else {
                            // Template matches — apply goal merging settings from host
                            if (sm && sm->valuestring)
                                app_settings.coop_stat_merge = (strcmp(sm->valuestring, "cumulative") == 0)
                                                                   ? COOP_STAT_CUMULATIVE
                                                                   : COOP_STAT_HIGHEST;
                            if (sc && sc->valuestring)
                                app_settings.coop_stat_checkbox = (strcmp(sc->valuestring, "host_only") == 0)
                                                                      ? COOP_STAT_CHECKBOX_HOST_ONLY
                                                                      : COOP_STAT_CHECKBOX_ANY_PLAYER;
                            if (cg && cg->valuestring)
                                app_settings.coop_custom_goal_mode = (strcmp(cg->valuestring, "host_only") == 0)
                                                                         ? COOP_CUSTOM_HOST_ONLY
                                                                         : COOP_CUSTOM_ANY_PLAYER;
                            log_message(LOG_INFO, "[COOP] Template validated and sync applied from host.\n");
                        }
                        cJSON_Delete(root);
                    }
                }
            }

            PROFILE_END(coop_template_sync);

            // --- Co-op Receiver: consume state updates from host ---
            PROFILE_BEGIN(coop_state_update, "coop_receiver_state");
            if (app_settings.network_mode == NETWORK_RECEIVER && g_coop_ctx) {
                static int rcv_last_applied_player_idx = -1;
                static int rcv_last_applied_ghost_idx = -1;

                SDL_LockMutex(g_coop_ctx->recv_mutex);

                bool new_data = g_coop_ctx->recv_data_ready;
                bool new_player_data = g_coop_ctx->recv_player_data_ready;
                bool player_view_changed = (tracker->selected_coop_player_idx != rcv_last_applied_player_idx) ||
                                           (tracker->selected_coop_ghost_idx != rcv_last_applied_ghost_idx);
                // After a template reinit (settings Apply), template_data has been
                // rebuilt from scratch and lost the merged-in progress. Force a
                // re-apply of the cached snapshot so counts/checkboxes come back
                // without needing to toggle the dropdown.
                bool force_resync = (tracker->coop_recv_resync_needed != 0);

                if (new_data) {
                    log_message(LOG_INFO, "[COOP DEBUG] Receiver: data ready. buf=%p size=%zu "
                                "sizeof(TemplateData)=%zu template_data=%p\n",
                                (void *) g_coop_ctx->recv_buffer,
                                g_coop_ctx->recv_buffer_size,
                                sizeof(TemplateData),
                                (void *) tracker->template_data);
                }

                // Determine which buffer to apply: per-player snapshot or merged
                if ((new_data || new_player_data || player_view_changed || force_resync) && tracker->template_data) {
                    const char *apply_buf = nullptr;
                    size_t apply_size = 0;
                    int sel = tracker->selected_coop_player_idx;
                    // A selected ghost lives at wire index (roster count + ghost idx),
                    // matching how the host appended ghost snapshots after the roster.
                    // Use the host's authoritative lobby count (what the host actually
                    // based the ghost indices on), not the locally-derived
                    // coop_player_count which can momentarily diverge.
                    int roster_n = g_coop_ctx->lobby_player_count;
                    int eff = (tracker->selected_coop_ghost_idx >= 0)
                                  ? roster_n + tracker->selected_coop_ghost_idx
                                  : sel;

                    if (eff >= 0 && eff < g_coop_ctx->recv_player_snapshot_count &&
                        g_coop_ctx->recv_player_buffers[eff] &&
                        g_coop_ctx->recv_player_buffer_sizes[eff] >= sizeof(TemplateData)) {
                        // Apply per-player (or per-ghost) snapshot
                        apply_buf = g_coop_ctx->recv_player_buffers[eff];
                        apply_size = g_coop_ctx->recv_player_buffer_sizes[eff];
                    } else if (g_coop_ctx->recv_merged_snapshot &&
                               g_coop_ctx->recv_merged_snapshot_size >= sizeof(TemplateData)) {
                        // Fall back to merged snapshot
                        apply_buf = g_coop_ctx->recv_merged_snapshot;
                        apply_size = g_coop_ctx->recv_merged_snapshot_size;
                    } else if (new_data && g_coop_ctx->recv_buffer &&
                               g_coop_ctx->recv_buffer_size >= sizeof(TemplateData)) {
                        // First data arrival, no persistent snapshot yet
                        apply_buf = g_coop_ctx->recv_buffer;
                        apply_size = g_coop_ctx->recv_buffer_size;
                    }

                    if (apply_buf && apply_size > 0) {
                        bool merged = merge_coop_progress(apply_buf, tracker->template_data);
                        if (merged) {
                            // Only mirror the host's timer when the data is genuinely
                            // fresh from the host (new_data or new_player_data). Cached
                            // per-player snapshots carry the host_time_since_last_update
                            // that was frozen in when the host serialized them, so
                            // applying them on a dropdown switch would spuriously reset
                            // the receiver's timer. The receiver keeps incrementing
                            // locally between fresh broadcasts, which keeps it in sync
                            // with the host.
                            bool fresh_from_host = (new_data || new_player_data);
                            if (fresh_from_host) {
                                tracker->time_since_last_update =
                                        tracker->template_data->host_time_since_last_update;
                            }
                            // Lightweight broadcast (recalculates % + IPC writes overlay
                            // header). Was g_needs_update, but on receiver_connected the
                            // heavy path skips file I/O yet still runs broadcast/merge
                            // bookkeeping the receiver doesn't need. At the host's 7Hz
                            // STATE_UPDATE cadence the heavy path was costing frame budget
                            // even with file ops skipped.
                            SDL_SetAtomicInt(&g_coop_broadcast_needed, 1);
                            SDL_SetAtomicInt(&g_game_data_changed, 1);
                            rcv_last_applied_player_idx = sel;
                            rcv_last_applied_ghost_idx = tracker->selected_coop_ghost_idx;
                            tracker->coop_recv_resync_needed = 0;
                            log_message(LOG_INFO, "[COOP] Receiver: applied %s state. "
                                        "overall_progress=%.1f%% (timer_mirrored=%s)\n",
                                        (tracker->selected_coop_ghost_idx >= 0)
                                            ? "per-ghost"
                                            : (sel >= 0 ? "per-player" : "merged"),
                                        tracker->template_data->overall_progress_percentage,
                                        fresh_from_host ? "yes" : "no");
                        } else {
                            log_message(LOG_ERROR, "[COOP DEBUG] Receiver: merge_coop_progress returned false!\n");
                        }
                    } else if (new_data) {
                        log_message(LOG_ERROR, "[COOP DEBUG] Receiver: data ready but SKIPPED. "
                                    "buf=%s size_ok=%s template=%s\n",
                                    g_coop_ctx->recv_buffer ? "yes" : "NO",
                                    g_coop_ctx->recv_buffer_size >= sizeof(TemplateData) ? "yes" : "NO",
                                    tracker->template_data ? "yes" : "NO");
                    }

                    if (new_data) g_coop_ctx->recv_data_ready = false;
                    if (g_coop_ctx->recv_player_data_ready) g_coop_ctx->recv_player_data_ready = false;
                } else if (g_coop_ctx->recv_data_ready) {
                    g_coop_ctx->recv_data_ready = false;
                }

                SDL_UnlockMutex(g_coop_ctx->recv_mutex);
            }
            PROFILE_END(coop_state_update);

            // --- Co-op Host: handle player-view dropdown change ---
            // Apply the cached snapshot for the newly selected player (or merged)
            // instead of triggering g_needs_update, which would re-read disk and
            // zero out remote players whose save files are stale.
            // (Receivers handle view changes in their own block above via
            // rcv_last_applied_player_idx, so we simply clear the flag there.)
            if (tracker->coop_view_dirty && app_settings.network_mode != NETWORK_HOST) {
                tracker->coop_view_dirty = 0;
            }
            if (app_settings.network_mode == NETWORK_HOST && tracker->coop_view_dirty &&
                tracker->template_data) {
                tracker->coop_view_dirty = 0;
                int sel = tracker->selected_coop_player_idx;
                bool ghost_view = (tracker->selected_coop_ghost_idx >= 0 &&
                                   tracker->selected_coop_ghost_uuid[0] != '\0');
                const char *buf = nullptr;
                size_t sz = 0;
                // view_rebuilt = template_data was already rebuilt directly from disk
                // (no cached snapshot needed). The cached snapshots only exist when
                // clients are connected; when hosting alone we must re-derive from
                // disk for every view switch, otherwise switching away from a ghost
                // would keep the previous view's progress.
                bool view_rebuilt = false;
                if (ghost_view) {
                    // Ghosts have no broadcast snapshot; rebuild the display straight
                    // from the ghost's on-disk files (they're local, so this is cheap).
                    tracker_update_coop_single_player_by_uuid(tracker, &app_settings,
                                                              tracker->selected_coop_ghost_uuid, "");
                    view_rebuilt = true;
                } else if (sel >= 0 && sel < MAX_COOP_PLAYERS && tracker->coop_player_snapshots[sel]) {
                    buf = tracker->coop_player_snapshots[sel];
                    sz = tracker->coop_player_snapshot_sizes[sel];
                } else if (sel >= 0 && sel < app_settings.coop_player_count) {
                    // Individual player, hosting alone: no cached snapshot, rebuild from disk.
                    tracker_update_coop_single_player(tracker, &app_settings, sel);
                    view_rebuilt = true;
                } else if (tracker->coop_merged_snapshot) {
                    buf = tracker->coop_merged_snapshot;
                    sz = tracker->coop_merged_snapshot_size;
                } else {
                    // All Players, hosting alone: no cached merged snapshot, rebuild from disk.
                    tracker_update_coop_merged(tracker, &app_settings);
                    view_rebuilt = true;
                }
                if (view_rebuilt || (buf && sz >= sizeof(TemplateData))) {
                    if (buf) merge_coop_progress(buf, tracker->template_data);
                    tracker_recalculate_progress(tracker, &app_settings);
                    tracker_update_title(tracker, &app_settings);
                    SDL_SetAtomicInt(&g_game_data_changed, 1); // push view to overlay via IPC

                    // Push the new template_data payload to the overlay via IPC.
                    // Do NOT use hermes_wants_ipc_flush here — that path also
                    // broadcasts to receivers, which would reset their timers to
                    // the frozen host_time_since_last_update from the cached
                    // merged snapshot. A host-side dropdown switch is purely a
                    // local view change and must not touch the network.
                    if (tracker->p_shared_data) {
#ifdef _WIN32
                        DWORD wait_result = WaitForSingleObject(tracker->h_mutex, 50);
                        if (wait_result == WAIT_OBJECT_0) {
#else
                            if (sem_wait(tracker->mutex) == 0) {
#endif
                            OverlayIPCHeader header;
                            if (!tracker_build_coop_sync_label(tracker, &app_settings,
                                                               header.world_name, MAX_PATH_LENGTH)) {
                                strncpy(header.world_name, tracker->world_name, MAX_PATH_LENGTH - 1);
                                header.world_name[MAX_PATH_LENGTH - 1] = '\0';
                            }
                            header.time_since_last_update = tracker->time_since_last_update;
                            fill_overlay_ipc_labels(&header, &app_settings);
                            fill_overlay_coop_state(&header, tracker, &app_settings);
                            char *buffer_head = tracker->p_shared_data->buffer;
                            memcpy(buffer_head, &header, sizeof(OverlayIPCHeader));
                            buffer_head += sizeof(OverlayIPCHeader);
                            size_t td_sz = serialize_template_data(tracker->template_data, buffer_head);
                            tracker->p_shared_data->data_size = sizeof(OverlayIPCHeader) + td_sz;
#ifdef _WIN32
                            ReleaseMutex(tracker->h_mutex);
#else
                            sem_post(tracker->mutex);
#endif
                        }
                    }
                }
            }

            // --- Co-op Host: check for queued custom goal mods every frame ---
            // Drain the mod queue every frame so it never overflows, but batch the
            // actual apply+broadcast into at most one full update per 150ms. Without
            // this, rapid checkbox clicks from a receiver on a slow connection flood
            // the host with large state-update broadcasts that fill the TCP send
            // buffer and cause send_all timeouts, which disconnect the client.
            {
                static CoopCustomGoalModMsg pending_rcv_mods[COOP_MAX_CUSTOM_MODS * 4];
                static int pending_rcv_mod_count = 0;
                static Uint64 rcv_mod_batch_deadline_ms = 0;

                bool host_listening = (app_settings.network_mode == NETWORK_HOST && g_coop_ctx &&
                                       coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING &&
                                       tracker->template_data);

                if (host_listening) {
                    // Drain inbound (from receivers) + outbound (host's own clicks/hotkeys)
                    // and batch them together. Both paths now feed this loop instead of
                    // calling tracker_apply_coop_mods directly per-event, which used to
                    // stall the UI thread on per-click settings.json rewrites.
                    CoopCustomGoalModMsg drained[COOP_MAX_CUSTOM_MODS];
                    int drained_count = coop_net_drain_custom_mods(g_coop_ctx, drained, COOP_MAX_CUSTOM_MODS);
                    for (int mi = 0; mi < drained_count; mi++) {
                        if (pending_rcv_mod_count < (int) (sizeof(pending_rcv_mods) / sizeof(pending_rcv_mods[0])))
                            pending_rcv_mods[pending_rcv_mod_count++] = drained[mi];
                    }
                    CoopCustomGoalModMsg host_drained[COOP_MAX_CUSTOM_MODS];
                    int host_drained_count = tracker_drain_host_mods(host_drained, COOP_MAX_CUSTOM_MODS);
                    for (int mi = 0; mi < host_drained_count; mi++) {
                        if (pending_rcv_mod_count < (int) (sizeof(pending_rcv_mods) / sizeof(pending_rcv_mods[0])))
                            pending_rcv_mods[pending_rcv_mod_count++] = host_drained[mi];
                    }
                    if ((drained_count > 0 || host_drained_count > 0) && rcv_mod_batch_deadline_ms == 0)
                        rcv_mod_batch_deadline_ms = SDL_GetTicks() + 150;

                    Uint64 now_ms = SDL_GetTicks();
                    if (pending_rcv_mod_count > 0 && rcv_mod_batch_deadline_ms > 0 &&
                        now_ms >= rcv_mod_batch_deadline_ms) {
                        tracker_apply_coop_mods(tracker, &app_settings, pending_rcv_mods, pending_rcv_mod_count);

                        // Build the dirty-player set (one entry per distinct source_uuid
                        // in the batch). Only those players' settings.json subtrees and
                        // therefore their per-player snapshots are affected by this batch.
                        int dirty_idx[COOP_MAX_CUSTOM_MODS];
                        int dirty_count = 0;
                        for (int mi = 0; mi < pending_rcv_mod_count; mi++) {
                            const char *suuid = pending_rcv_mods[mi].source_uuid;
                            if (suuid[0] == '\0') continue;
                            int pi = -1;
                            for (int p = 0; p < app_settings.coop_player_count; p++) {
                                if (strcmp(app_settings.coop_players[p].uuid, suuid) == 0) {
                                    pi = p;
                                    break;
                                }
                            }
                            if (pi < 0) continue;
                            bool seen = false;
                            for (int d = 0; d < dirty_count; d++) {
                                if (dirty_idx[d] == pi) {
                                    seen = true;
                                    break;
                                }
                            }
                            if (!seen) dirty_idx[dirty_count++] = pi;
                        }

                        // Save the host's current view bytes. tracker_update_coop_*
                        // helpers below clobber template_data with each player's
                        // computed view, so we serialize first and restore at the end.
                        char *saved_view = (char *) malloc(4 * 1024 * 1024);
                        char *pp_work = (char *) malloc(4 * 1024 * 1024);
                        size_t saved_view_size = 0;
                        if (saved_view && pp_work) {
                            saved_view_size = serialize_template_data(tracker->template_data,
                                                                      saved_view);

                            // Refresh per-player snapshots for dirty players only.
                            for (int d = 0; d < dirty_count; d++) {
                                int pi = dirty_idx[d];
                                tracker_update_coop_single_player(tracker, &app_settings, pi);
                                size_t sz = serialize_template_data(tracker->template_data, pp_work);
                                char *buf = (char *) malloc(sz);
                                if (buf) {
                                    memcpy(buf, pp_work, sz);
                                    free(tracker->coop_player_snapshots[pi]);
                                    tracker->coop_player_snapshots[pi] = buf;
                                    tracker->coop_player_snapshot_sizes[pi] = sz;
                                }
                            }

                            // Rebuild the merged snapshot using the canonical merge
                            // function so the All-Players view honors the configured
                            // merge rules (Any Player / Host Only / Cumulative /
                            // Highest) instead of an optimistic per-click overwrite.
                            tracker_update_coop_merged(tracker, &app_settings);
                            size_t merged_sz = serialize_template_data(tracker->template_data, pp_work);
                            char *merged_buf = (char *) malloc(merged_sz);
                            if (merged_buf) {
                                memcpy(merged_buf, pp_work, merged_sz);
                                free(tracker->coop_merged_snapshot);
                                tracker->coop_merged_snapshot = merged_buf;
                                tracker->coop_merged_snapshot_size = merged_sz;
                            }

                            // Restore the host's display. For All-Players, the merged
                            // rebuild already left template_data in the right state.
                            // For an individual view, pull from that player's snapshot
                            // (just refreshed if dirty, otherwise still valid since
                            // its disk + settings.json subtree didn't change).
                            int sel = tracker->selected_coop_player_idx;
                            if (sel >= 0 && sel < MAX_COOP_PLAYERS &&
                                tracker->coop_player_snapshots[sel] &&
                                tracker->coop_player_snapshot_sizes[sel] >= sizeof(TemplateData)) {
                                merge_coop_progress(tracker->coop_player_snapshots[sel],
                                                    tracker->template_data);
                            } else if (sel >= 0 && saved_view_size > 0) {
                                merge_coop_progress(saved_view, tracker->template_data);
                            }
                            tracker_recalculate_progress(tracker, &app_settings);
                        }
                        free(saved_view);
                        free(pp_work);

                        log_message(LOG_INFO, "[COOP] Applied %d batched custom goal modification(s).\n",
                                    pending_rcv_mod_count);
                        pending_rcv_mod_count = 0;
                        rcv_mod_batch_deadline_ms = 0;
                        // Lightweight broadcast (NOT g_needs_update). The heavy path
                        // re-reads settings.json AND every game file from disk + does
                        // the full per-player merge — way too expensive to run at the
                        // 7Hz cadence of clicks. dmon will still trigger heavy updates
                        // for actual game-data changes.
                        SDL_SetAtomicInt(&g_coop_broadcast_needed, 1);
                    }
                } else {
                    // Lobby ended; discard any mods that accumulated before the lobby
                    // dropped so they don't apply to a future session.
                    pending_rcv_mod_count = 0;
                    rcv_mod_batch_deadline_ms = 0;
                    // Also drop any host mods that were queued but never flushed.
                    CoopCustomGoalModMsg sink[COOP_MAX_CUSTOM_MODS];
                    while (tracker_drain_host_mods(sink, COOP_MAX_CUSTOM_MODS) > 0) {
                    }
                }
            }

            // Legacy (<=1.6.4) receivers: 1/sec fallback upload in case dmon misses a
            // change. The helper throttles internally and no-ops for non-legacy versions.
            receiver_maybe_upload_legacy_stats(tracker, &app_settings, /*force*/ false);

            // Legacy (<=1.6.4) host: if a receiver just pushed new stats bytes into the
            // cache, force a full re-merge so their progress shows up without waiting
            // for the host's own files to change.
            if (app_settings.network_mode == NETWORK_HOST && g_coop_ctx &&
                coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING &&
                coop_net_legacy_upload_consume(g_coop_ctx)) {
                SDL_SetAtomicInt(&g_needs_update, 1);
            }

            // Check if dmon (or manual update through custom goal) has requested an update
            // Use SDL_SetAtomicInt to check AND reset the flag atomically.
            PROFILE_BEGIN(needs_update, "tracker_update_full");
            if (SDL_SetAtomicInt(&g_needs_update, 0) == 1) {
                // The Visual Layout Editor shows every goal incomplete on the map, while the overlay
                // keeps getting the real progress (and the template's current "Hidden" flags). The
                // map's state between updates is that incomplete one, so it is kept aside here, the
                // world is read and sent to the overlay as usual, and it is put back afterwards.
                char *vle_incomplete_state = nullptr;
                if (tracker->is_visual_layout_editing && tracker->template_data) {
                    vle_incomplete_state = (char *) malloc(4 * 1024 * 1024);
                    if (vle_incomplete_state) serialize_template_data(tracker->template_data, vle_incomplete_state);
                }
                if (tracker->template_data) tracker->template_data->world_reading_paused = false;
                // Full update covers broadcast needs too
                SDL_SetAtomicInt(&g_coop_broadcast_needed, 0);
                // --- TODO: Debug Print ---
                log_message(LOG_INFO, "[DEBUG - MAIN] g_needs_update was 1. Triggering full tracker update.\n");
                // ----------------

                // Receiver mode: skip file reading when connected (data comes from host)
                bool receiver_connected = (app_settings.network_mode == NETWORK_RECEIVER &&
                                           g_coop_ctx && coop_net_get_state(g_coop_ctx) == COOP_NET_CONNECTED);
                // Legacy (<=1.6.4) receivers push their stats .dat to the host on every
                // dmon-driven update so the host can merge all players' progress.
                if (receiver_connected) {
                    receiver_maybe_upload_legacy_stats(tracker, &app_settings, /*force*/ true);
                }
                if (!receiver_connected) {
                    MC_Version version = settings_get_version_from_string(app_settings.version_str);

                    // Step 1: Find the latest world (and fallback file paths)
                    find_player_data_files(
                        tracker->saves_path,
                        version,
                        app_settings.using_stats_per_world_legacy,
                        &app_settings,
                        tracker->world_name,
                        tracker->advancements_path,
                        tracker->stats_path,
                        tracker->unlocks_path,
                        MAX_PATH_LENGTH
                    );

                    // Step 2: If the local player's UUID is known, override file paths
                    // with exact UUID-based matches. This eliminates reading wrong files
                    // when multiple players' data exists in the same world folder.
                    if (app_settings.local_player.uuid[0] != '\0' &&
                        tracker->world_name[0] != '\0' &&
                        strcmp(tracker->world_name, "No Worlds Found") != 0) {
                        char uuid_adv[MAX_PATH_LENGTH] = {};
                        char uuid_stats[MAX_PATH_LENGTH] = {};
                        char uuid_unlocks[MAX_PATH_LENGTH] = {};
                        find_player_data_files_for_uuid(
                            tracker->saves_path, version,
                            app_settings.using_stats_per_world_legacy,
                            tracker->world_name,
                            app_settings.local_player.uuid,
                            app_settings.local_player.username,
                            uuid_adv, uuid_stats, uuid_unlocks, MAX_PATH_LENGTH
                        );
                        // Override only if the UUID-based file was found; keep the
                        // generic fallback otherwise (e.g. single-player world with
                        // only one file that we just haven't linked an account for yet).
                        if (uuid_stats[0] != '\0') {
                            strncpy(tracker->stats_path, uuid_stats, MAX_PATH_LENGTH - 1);
                            tracker->stats_path[MAX_PATH_LENGTH - 1] = '\0';
                        }
                        if (uuid_adv[0] != '\0') {
                            strncpy(tracker->advancements_path, uuid_adv, MAX_PATH_LENGTH - 1);
                            tracker->advancements_path[MAX_PATH_LENGTH - 1] = '\0';
                        }
                        if (uuid_unlocks[0] != '\0') {
                            strncpy(tracker->unlocks_path, uuid_unlocks, MAX_PATH_LENGTH - 1);
                            tracker->unlocks_path[MAX_PATH_LENGTH - 1] = '\0';
                        }
                    }

                    // Re-detect the Hermes play.log.enc handle for the current
                    // world. The world may have changed since the last reinit, or
                    // the file may not have existed when the world first loaded
                    // (Hermes creates it lazily). No-op when already attached to
                    // the current world, so the live read offset is preserved.
                    tracker_refresh_hermes_log(tracker, &app_settings);

                    // Ghost players: refresh from on-disk save files independently
                    // of client count. Ghosts exist precisely when nobody is
                    // connected (mid-run disconnects, players who never joined via
                    // Advancely), so this must run even with 0 clients and on relay.
                    // The function no-ops unless host mode + the toggle is on.
                    tracker_refresh_ghost_players(tracker, &app_settings, version);

                    // When the ghost roster changes, re-broadcast the player list so
                    // receiver dropdowns mirror the host's ghost entries. (Live-lobby
                    // changes are broadcast by the net thread; ghost discovery runs
                    // here on the main thread, so it must push the update itself.)
                    if (g_coop_ctx && coop_net_ghosts_changed(g_coop_ctx)) {
                        coop_net_broadcast_player_list(g_coop_ctx);
                    }

                    // Co-op Host: merge all players' data and broadcast
                    if (app_settings.network_mode == NETWORK_HOST &&
                        coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING &&
                        coop_net_get_client_count(g_coop_ctx) > 0) {
                        log_message(LOG_INFO, "[COOP DEBUG] Host: entering coop merge path. "
                                    "player_count=%d, client_count=%d\n",
                                    app_settings.coop_player_count,
                                    coop_net_get_client_count(g_coop_ctx));
                        tracker_update_coop_merged(tracker, &app_settings);

                        // Drain and apply any custom goal modifications from receivers
                        CoopCustomGoalModMsg mods[COOP_MAX_CUSTOM_MODS];
                        int mod_count = coop_net_drain_custom_mods(g_coop_ctx, mods, COOP_MAX_CUSTOM_MODS);
                        if (mod_count > 0) {
                            tracker_apply_coop_mods(tracker, &app_settings, mods, mod_count);
                            log_message(LOG_INFO, "[COOP] Applied %d custom goal modification(s).\n", mod_count);
                        }

                        // Reset host timer BEFORE broadcast so receivers get
                        // the post-update value (0) instead of the stale pre-update time.
                        tracker->time_since_last_update = 0.0f;
                        tracker->template_data->host_time_since_last_update = 0.0f;

                        // Broadcast merged state to all receivers and save a copy for restore
                        char *merged_snapshot = nullptr;
                        size_t merged_snapshot_size = 0; {
                            char *broadcast_buf = (char *) malloc(4 * 1024 * 1024);
                            if (broadcast_buf) {
                                size_t broadcast_size = serialize_template_data(tracker->template_data, broadcast_buf);
                                log_message(
                                    LOG_INFO, "[COOP DEBUG] Host: broadcast_size=%zu, overall_progress=%.1f%%\n",
                                    broadcast_size,
                                    tracker->template_data
                                        ? tracker->template_data->overall_progress_percentage
                                        : -1.0f);
                                if (broadcast_size > 0) {
                                    coop_net_broadcast(g_coop_ctx, broadcast_buf, broadcast_size);
                                    // Keep a copy so we can restore merged view without re-reading disk
                                    merged_snapshot = (char *) malloc(broadcast_size);
                                    if (merged_snapshot) {
                                        memcpy(merged_snapshot, broadcast_buf, broadcast_size);
                                        merged_snapshot_size = broadcast_size;
                                    }
                                }
                                free(broadcast_buf);
                            }
                        }

                        // Broadcast per-player progress snapshots so receivers can
                        // use the player dropdown to view individual progress.
                        // Also cache each snapshot on the Tracker so the host's
                        // dropdown can switch views without re-reading game files
                        // (disk files only update when the game actually saves).
                        {
                            int pc = app_settings.coop_player_count;

                            // Snapshot the ghost roster (UUIDs) so each ghost's
                            // individual progress is broadcast too. They occupy wire
                            // indices [pc .. pc+gn), matching the order ghosts appear
                            // in the player-list JSON, so the receiver maps a selected
                            // ghost to (coop_player_count + ghost_idx).
                            char ghost_uuids[COOP_MAX_LOBBY][48];
                            int gn = 0;
                            if (g_coop_ctx) {
                                SDL_LockMutex(g_coop_ctx->lobby_mutex);
                                gn = g_coop_ctx->ghost_player_count;
                                if (pc + gn > COOP_MAX_LOBBY) gn = COOP_MAX_LOBBY - pc;
                                if (gn < 0) gn = 0;
                                for (int gi = 0; gi < gn; gi++) {
                                    strncpy(ghost_uuids[gi], g_coop_ctx->ghost_players[gi].uuid, 47);
                                    ghost_uuids[gi][47] = '\0';
                                }
                                SDL_UnlockMutex(g_coop_ctx->lobby_mutex);
                            }

                            int total = pc + gn;
                            char **pp_bufs = (char **) calloc(total, sizeof(char *));
                            size_t *pp_sizes = (size_t *) calloc(total, sizeof(size_t));
                            char *pp_work = (char *) malloc(4 * 1024 * 1024);
                            if (pp_bufs && pp_sizes && pp_work) {
                                for (int pi = 0; pi < pc; pi++) {
                                    tracker_update_coop_single_player(tracker, &app_settings, pi);
                                    size_t sz = serialize_template_data(tracker->template_data, pp_work);
                                    pp_bufs[pi] = (char *) malloc(sz);
                                    if (pp_bufs[pi]) {
                                        memcpy(pp_bufs[pi], pp_work, sz);
                                        pp_sizes[pi] = sz;
                                    }
                                }
                                for (int gi = 0; gi < gn; gi++) {
                                    tracker_update_coop_single_player_by_uuid(tracker, &app_settings,
                                                                              ghost_uuids[gi], "");
                                    size_t sz = serialize_template_data(tracker->template_data, pp_work);
                                    pp_bufs[pc + gi] = (char *) malloc(sz);
                                    if (pp_bufs[pc + gi]) {
                                        memcpy(pp_bufs[pc + gi], pp_work, sz);
                                        pp_sizes[pc + gi] = sz;
                                    }
                                }
                                coop_net_broadcast_player_states(g_coop_ctx, pp_bufs, pp_sizes, total);

                                // Move per-player snapshots into the tracker cache
                                // (replacing any previous copies). Both roster and ghost
                                // snapshots are cached so the lighter-weight broadcast
                                // paths can re-send the full set (roster + ghosts) without
                                // re-reading disk — otherwise a roster-only re-broadcast
                                // would wipe the ghost snapshots on receivers.
                                for (int pi = 0; pi < MAX_COOP_PLAYERS; pi++) {
                                    if (tracker->coop_player_snapshots[pi]) {
                                        free(tracker->coop_player_snapshots[pi]);
                                        tracker->coop_player_snapshots[pi] = nullptr;
                                    }
                                    tracker->coop_player_snapshot_sizes[pi] = 0;
                                }
                                for (int gi = 0; gi < COOP_MAX_LOBBY; gi++) {
                                    if (tracker->coop_ghost_snapshots[gi]) {
                                        free(tracker->coop_ghost_snapshots[gi]);
                                        tracker->coop_ghost_snapshots[gi] = nullptr;
                                    }
                                    tracker->coop_ghost_snapshot_sizes[gi] = 0;
                                }
                                for (int pi = 0; pi < pc && pi < MAX_COOP_PLAYERS; pi++) {
                                    tracker->coop_player_snapshots[pi] = pp_bufs[pi];
                                    tracker->coop_player_snapshot_sizes[pi] = pp_sizes[pi];
                                    pp_bufs[pi] = nullptr; // ownership transferred
                                }
                                for (int gi = 0; gi < gn; gi++) {
                                    tracker->coop_ghost_snapshots[gi] = pp_bufs[pc + gi];
                                    tracker->coop_ghost_snapshot_sizes[gi] = pp_sizes[pc + gi];
                                    pp_bufs[pc + gi] = nullptr; // ownership transferred
                                }
                                tracker->coop_ghost_snapshot_count = gn;

                                // Restore host's display: ghost, single player, or merged.
                                if (tracker->selected_coop_ghost_idx >= 0 &&
                                    tracker->selected_coop_ghost_uuid[0] != '\0') {
                                    tracker_update_coop_single_player_by_uuid(
                                        tracker, &app_settings, tracker->selected_coop_ghost_uuid, "");
                                } else if (tracker->selected_coop_player_idx >= 0 &&
                                           tracker->selected_coop_player_idx < pc &&
                                           tracker->coop_player_snapshots[tracker->selected_coop_player_idx]) {
                                    int sel = tracker->selected_coop_player_idx;
                                    merge_coop_progress(tracker->coop_player_snapshots[sel],
                                                        tracker->template_data);
                                } else if (merged_snapshot) {
                                    merge_coop_progress(merged_snapshot, tracker->template_data);
                                }
                                tracker_recalculate_progress(tracker, &app_settings);
                            }
                            free(pp_bufs);
                            free(pp_sizes);
                            free(pp_work);
                        }

                        // Cache the merged snapshot on the tracker too. Ownership transfers.
                        if (tracker->coop_merged_snapshot) {
                            free(tracker->coop_merged_snapshot);
                        }
                        tracker->coop_merged_snapshot = merged_snapshot;
                        tracker->coop_merged_snapshot_size = merged_snapshot_size;
                        merged_snapshot = nullptr;

                        // Manual toggles / custom goal changes drove us through a full
                        // disk rebuild, which wiped any Hermes progress that hadn't yet
                        // autosaved. Re-apply the Hermes events on top of the fresh
                        // per-player and merged snapshots so the UI doesn't regress to
                        // stale disk state. Sets g_coop_broadcast_needed if anything
                        // changed so receivers get the corrected view.
                        tracker_hermes_replay_window(tracker, &app_settings, 0);
                    } else {
                        // A host with the ghost toggle on and ghosts discovered must
                        // still run the merge path even with nobody connected, so
                        // disconnected / offline players' progress counts toward the
                        // group total. Check the live ghost count (refreshed above).
                        int ghost_n = 0;
                        if (app_settings.network_mode == NETWORK_HOST &&
                            app_settings.coop_read_all_save_files && g_coop_ctx) {
                            SDL_LockMutex(g_coop_ctx->lobby_mutex);
                            ghost_n = g_coop_ctx->ghost_player_count;
                            SDL_UnlockMutex(g_coop_ctx->lobby_mutex);
                        }

                        if (ghost_n > 0) {
                            // Merge local roster + ghosts (no broadcast: nobody connected).
                            tracker_update_coop_merged(tracker, &app_settings);
                            tracker_hermes_replay_window(tracker, &app_settings, 0);

                            // The merge above leaves the All-Players view in template_data.
                            // If the dropdown has an individual player or ghost selected,
                            // re-derive that single view so the selection persists across
                            // game-file updates (rebuilds from local disk, which is cheap).
                            if (tracker->selected_coop_ghost_idx >= 0 &&
                                tracker->selected_coop_ghost_uuid[0] != '\0') {
                                tracker_update_coop_single_player_by_uuid(
                                    tracker, &app_settings, tracker->selected_coop_ghost_uuid, "");
                            } else if (tracker->selected_coop_player_idx >= 0 &&
                                       tracker->selected_coop_player_idx < app_settings.coop_player_count) {
                                tracker_update_coop_single_player(
                                    tracker, &app_settings, tracker->selected_coop_player_idx);
                            }
                        } else {
                            // Singleplayer or host with no clients and no ghosts: normal update
                            tracker_update(tracker, &app_settings);
                            tracker_hermes_replay_window(tracker, &app_settings, 0);
                            // Host alone in a lobby: the singleplayer rebuild doesn't
                            // stamp contributor UUIDs, so post-stamp the local player
                            // so faces still render in the All Players view.
                            if (app_settings.network_mode == NETWORK_HOST &&
                                g_coop_ctx &&
                                coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING &&
                                app_settings.local_player.uuid[0] != '\0') {
                                tracker_stamp_solo_coop_contributor(tracker, app_settings.local_player.uuid);
                            }
                        }
                    }
                }

                // Update TITLE of the tracker window with some info, similar to the debug print
                tracker_update_title(tracker, &app_settings);

                // Check if the update was triggered by a game file change or hotkey press of counter
                // Reset the timer BEFORE writing to IPC so the overlay gets "0s" instead of the old time.
                if (SDL_SetAtomicInt(&g_game_data_changed, 0) == 1) {
                    // Reset the timer as the update has happened
                    // Receivers mirror the host's timer (set during merge), so skip the reset
                    bool rcv_connected = (app_settings.network_mode == NETWORK_RECEIVER &&
                                          g_coop_ctx && coop_net_get_state(g_coop_ctx) == COOP_NET_CONNECTED);
                    if (!rcv_connected) {
                        tracker->time_since_last_update = 0.0f;
                    }

                    // REDUCE SPAM, only print when update was triggered by game file change
                    // Print debug status (individual prints use log_message function)
                    tracker_print_debug_status(tracker, &app_settings);
                }

                // --- DATA WRITING TO COMMUNICATE WITH OVERLAY ---
                if (tracker->p_shared_data) {
#ifdef _WIN32
                    DWORD wait_result = WaitForSingleObject(tracker->h_mutex, 50); // Wait up to 50ms
                    if (wait_result == WAIT_OBJECT_0) {
#else
                        if (sem_wait(tracker->mutex) == 0) {
#endif
                        // --- Critical Section: We have the lock ---

                        OverlayIPCHeader header;
                        // For receivers, show co-op sync label in overlay world name
                        if (!tracker_build_coop_sync_label(tracker, &app_settings,
                                                           header.world_name, MAX_PATH_LENGTH)) {
                            strncpy(header.world_name, tracker->world_name, MAX_PATH_LENGTH - 1);
                            header.world_name[MAX_PATH_LENGTH - 1] = '\0';
                        }
                        header.time_since_last_update = tracker->time_since_last_update;
                        fill_overlay_ipc_labels(&header, &app_settings);
                        fill_overlay_coop_state(&header, tracker, &app_settings);

                        // Get a pointer to the beginning of the shared buffer.
                        char *buffer_head = tracker->p_shared_data->buffer;

                        // 1. Copy the header to the start of the buffer.
                        memcpy(buffer_head, &header, sizeof(OverlayIPCHeader));
                        buffer_head += sizeof(OverlayIPCHeader); // Move the pointer past the header.

                        // 2. Serialize the main template data immediately after the header.
                        size_t template_data_size = serialize_template_data(tracker->template_data, buffer_head);

                        // 3. The total data size is the header + the serialized template data.
                        tracker->p_shared_data->data_size = sizeof(OverlayIPCHeader) + template_data_size;

                        // --- End of Critical Section ---
#ifdef _WIN32
                        ReleaseMutex(tracker->h_mutex);
#else
                        sem_post(tracker->mutex);
#endif
                    }
                }

                // Back to the incomplete map. The real progress is no longer in memory then, so it
                // must not be written to settings.json until the next read.
                if (vle_incomplete_state) {
                    if (tracker->template_data) {
                        merge_coop_progress(vle_incomplete_state, tracker->template_data);
                        tracker_recalculate_progress(tracker, &app_settings);
                        tracker->template_data->world_reading_paused = true;
                    }
                    free(vle_incomplete_state);
                }
            }

            // Lightweight custom goal broadcast: no file re-reading, just recalculate + broadcast + IPC
            else if (SDL_SetAtomicInt(&g_coop_broadcast_needed, 0) == 1) {
                PROFILE_SCOPE("coop_broadcast_light");
                log_message(LOG_INFO, "[COOP] Custom goal change — broadcasting without full re-merge.\n");
                tracker_recalculate_progress(tracker, &app_settings);

                // Reset timer before broadcast so receivers get the updated value
                if (SDL_SetAtomicInt(&g_game_data_changed, 0) == 1) {
                    tracker->time_since_last_update = 0.0f;
                    if (tracker->template_data)
                        tracker->template_data->host_time_since_last_update = 0.0f;
                    tracker_print_debug_status(tracker, &app_settings);
                }

                // Broadcast to receivers
                if (app_settings.network_mode == NETWORK_HOST && g_coop_ctx &&
                    coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING &&
                    coop_net_get_client_count(g_coop_ctx) > 0) {
                    // Prefer broadcasting the cached merged snapshot so receivers
                    // get the merged view regardless of what the host's dropdown
                    // currently shows. Fall back to template_data if the cache
                    // isn't populated yet.
                    if (tracker->coop_merged_snapshot && tracker->coop_merged_snapshot_size > 0) {
                        coop_net_broadcast(g_coop_ctx, tracker->coop_merged_snapshot,
                                           tracker->coop_merged_snapshot_size);
                    } else {
                        char *broadcast_buf = (char *) malloc(4 * 1024 * 1024);
                        if (broadcast_buf) {
                            size_t broadcast_size = serialize_template_data(tracker->template_data, broadcast_buf);
                            if (broadcast_size > 0) {
                                coop_net_broadcast(g_coop_ctx, broadcast_buf, broadcast_size);
                            }
                            free(broadcast_buf);
                        }
                    }

                    // Also broadcast the per-player snapshots so receivers can
                    // switch views via the dropdown and see live Hermes updates
                    // (including multi-stage goal stages) instead of stale data
                    // from the last disk save.
                    {
                        int pc = app_settings.coop_player_count;
                        int gn = tracker->coop_ghost_snapshot_count;
                        int total = pc + gn;
                        if (total > 0) {
                            char **pp_bufs = (char **) calloc(total, sizeof(char *));
                            size_t *pp_sizes = (size_t *) calloc(total, sizeof(size_t));
                            if (pp_bufs && pp_sizes) {
                                for (int pi = 0; pi < pc; pi++) {
                                    pp_bufs[pi] = tracker->coop_player_snapshots[pi];
                                    pp_sizes[pi] = tracker->coop_player_snapshot_sizes[pi];
                                }
                                for (int gi = 0; gi < gn; gi++) {
                                    pp_bufs[pc + gi] = tracker->coop_ghost_snapshots[gi];
                                    pp_sizes[pc + gi] = tracker->coop_ghost_snapshot_sizes[gi];
                                }
                                coop_net_broadcast_player_states(g_coop_ctx, pp_bufs, pp_sizes, total);
                            }
                            free(pp_bufs);
                            free(pp_sizes);
                        }
                    }
                }

                tracker_update_title(tracker, &app_settings);

                // IPC write to overlay
                if (tracker->p_shared_data) {
#ifdef _WIN32
                    DWORD wait_result = WaitForSingleObject(tracker->h_mutex, 50);
                    if (wait_result == WAIT_OBJECT_0) {
#else
                        if (sem_wait(tracker->mutex) == 0) {
#endif
                        OverlayIPCHeader header;
                        if (!tracker_build_coop_sync_label(tracker, &app_settings,
                                                           header.world_name, MAX_PATH_LENGTH)) {
                            strncpy(header.world_name, tracker->world_name, MAX_PATH_LENGTH - 1);
                            header.world_name[MAX_PATH_LENGTH - 1] = '\0';
                        }
                        header.time_since_last_update = tracker->time_since_last_update;
                        fill_overlay_ipc_labels(&header, &app_settings);
                        fill_overlay_coop_state(&header, tracker, &app_settings);
                        char *buffer_head = tracker->p_shared_data->buffer;
                        memcpy(buffer_head, &header, sizeof(OverlayIPCHeader));
                        buffer_head += sizeof(OverlayIPCHeader);
                        size_t template_data_size = serialize_template_data(tracker->template_data, buffer_head);
                        tracker->p_shared_data->data_size = sizeof(OverlayIPCHeader) + template_data_size;
#ifdef _WIN32
                        ReleaseMutex(tracker->h_mutex);
#else
                        sem_post(tracker->mutex);
#endif
                    }
                }
            }

            // Continuous Update - Update the time in shared memory every frame so the overlay timer ticks
            else if (tracker->p_shared_data) {
                PROFILE_SCOPE("ipc_header_continuous");
#ifdef _WIN32
                if (WaitForSingleObject(tracker->h_mutex, 5) == WAIT_OBJECT_0) {
#else
                    if (sem_wait(tracker->mutex) == 0) {
#endif
                    // Update ONLY the header part of shared memory to keep the timer in sync
                    OverlayIPCHeader header;
                    // For receivers, show co-op sync label in overlay world name
                    if (!tracker_build_coop_sync_label(tracker, &app_settings,
                                                       header.world_name, MAX_PATH_LENGTH)) {
                        strncpy(header.world_name, tracker->world_name, MAX_PATH_LENGTH - 1);
                        header.world_name[MAX_PATH_LENGTH - 1] = '\0';
                    }
                    header.time_since_last_update = tracker->time_since_last_update;
                    fill_overlay_ipc_labels(&header, &app_settings);
                    fill_overlay_coop_state(&header, tracker, &app_settings);

                    // Write header at the start of buffer
                    memcpy(tracker->p_shared_data->buffer, &header, sizeof(OverlayIPCHeader));

                    // Do NOT change data_size here if we aren't writing the full payload,
                    // or ensure data_size reflects valid data.
                    // Since we aren't overwriting the template data part of the buffer, it remains valid.

#ifdef _WIN32
                    ReleaseMutex(tracker->h_mutex);
#else
                    sem_post(tracker->mutex);
#endif
                }
            }
            PROFILE_END(needs_update);

            // --- Update Title Bar Timer ---
            // Refresh the window title every 0.1s to update the "Upd:" timer, very light-weight operation
            PROFILE_BEGIN(update_title, "tracker_update_title");
            static float title_update_timer = 0.0f;
            title_update_timer += deltaTime;
            if (title_update_timer >= 0.1f) {
                tracker_update_title(tracker, &app_settings);
                title_update_timer = 0.0f;
            }
            PROFILE_END(update_title);

            // IMGUI RENDERING
            PROFILE_BEGIN(imgui_newframe, "imgui_new_frame");
            ImGui_ImplSDLRenderer3_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            hotkeys_after_new_frame();
            PROFILE_END(imgui_newframe);

            // Load the welcome window
            welcome_render_gui(&show_welcome_window, &app_settings, tracker, g_logo_texture);

            // The one-time launch-milestone support ask (only for users with the welcome off)
            support_milestone_render_gui(&show_support_milestone_window, &app_settings, tracker, g_logo_texture);

            // Release notes window
            if (show_release_notes_window) {
                ImGui::Begin("Update Successful!", &show_release_notes_window, ImGuiWindowFlags_AlwaysAutoResize);

                // Render the logo texture on "Updated Successful!" window if it exists
                if (g_logo_texture) {
                    float w, h;
                    SDL_GetTextureSize(g_logo_texture, &w, &h);

                    // Calculate a new size while maintaining the aspect ratio
                    const float target_width = ADVANCELY_LOGO_SIZE; // This adjusts the image size
                    float aspect_ratio = h / w;
                    ImVec2 new_size = ImVec2(target_width, target_width * aspect_ratio);

                    // Use the new size in the Image function
                    ImGui::Image((ImTextureID) g_logo_texture, new_size);
                    ImGui::Spacing();
                }

                ImGui::Text("Advancely has been updated to the latest version!");
                ImGui::Separator();
                ImGui::Spacing();

                render_support_pitch(460.0f);

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                ImGui::Text("Click the button below to see what's new on GitHub.");
                ImGui::Spacing();
                if (ImGui::Button("View Release Notes")) {
                    SDL_OpenURL(release_url_buffer);
                    show_release_notes_window = false; // Close window after clicking
                }
                ImGui::End();
            }

            // Render the tracker GUI USING ImGui
            PROFILE_BEGIN(render_tracker, "tracker_render_gui");
            tracker_render_gui(tracker, &app_settings);
            PROFILE_END(render_tracker);

            if (tracker->settings_button_pressed) {
                if (g_force_open_reason == FORCE_OPEN_NONE) settings_opened = !settings_opened;
                tracker->settings_button_pressed = false;
            }

            // Render settings window in tracker window
            // settings_opened flag is triggered by Esc key -> tracker_events() and global event handler,
            // or by the "Settings" button in the tracker's control bar
            PROFILE_BEGIN(render_settings, "settings_render_gui");
            settings_render_gui(&settings_opened, &app_settings, tracker->roboto_font, tracker, &g_force_open_reason,
                                &tracker->temp_creator_window_open);
            PROFILE_END(render_settings);

            // Render the template creator window
            PROFILE_BEGIN(render_temp_creator, "temp_creator_render_gui");
            temp_creator_render_gui(&tracker->temp_creator_window_open, &app_settings, tracker->roboto_font, tracker);
            PROFILE_END(render_temp_creator);

            // --- Quit Confirmation Popup ---
            CoopNetState quit_net_state = g_coop_ctx ? coop_net_get_state(g_coop_ctx) : COOP_NET_IDLE;
            bool quit_lobby_active = (quit_net_state == COOP_NET_LISTENING || quit_net_state == COOP_NET_CONNECTED
                                      || quit_net_state == COOP_NET_CONNECTING);
            if (tracker->quit_requested) {
                tracker->quit_popup_active = true;
                tracker->quit_requested = false;
            }
            if (tracker->quit_popup_active) {
                ImGui::OpenPopup("Unsaved Changes##quit");
            }

            // Center the popup on screen
            ImVec2 center = ImGui::GetMainViewport()->GetCenter();
            ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

            if (ImGui::BeginPopupModal("Unsaved Changes##quit", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
                bool unsaved_settings = tracker->settings_has_unsaved_changes;
                bool unsaved_template = tracker->template_editor_has_unsaved_changes;
                bool has_unsaved = unsaved_settings || unsaved_template;

                ImGui::Text("Please note before exiting:");
                ImGui::Spacing();
                if (unsaved_settings) {
                    ImGui::BulletText("You have unsaved changes in Settings");
                }
                if (unsaved_template) {
                    ImGui::BulletText("You have unsaved changes in the Template Editor");
                }
                if (quit_lobby_active) {
                    ImGui::BulletText("A co-op lobby is currently active");
                }
                ImGui::Spacing();
                if (has_unsaved) {
                    ImGui::Text("Are you sure you want to exit without saving?");
                } else {
                    ImGui::Text("Are you sure you want to exit?");
                }
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                // Exit button (Enter to confirm)
                bool enter_pressed = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter);
                if (ImGui::Button("Exit Without Saving") || enter_pressed) {
                    is_running = false;
                    tracker->quit_popup_active = false;
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::IsItemHovered()) {
                    char tooltip_buf[128];
                    snprintf(tooltip_buf, sizeof(tooltip_buf),
                             "Discard all unsaved changes and close Advancely.\n"
                             "You can also press 'ENTER'.");
                    ImGui::SetTooltip("%s", tooltip_buf);
                }

                ImGui::SameLine();

                // Cancel button (ESC to cancel)
                bool esc_pressed = ImGui::IsKeyPressed(ImGuiKey_Escape);
                if (ImGui::Button("Cancel") || esc_pressed) {
                    // If the popup was triggered by closing the overlay window,
                    // the overlay process is already gone but settings still say
                    // it should be enabled. Re-spawn it via the apply flag so
                    // cancelling actually returns the user to a working state.
                    bool overlay_alive = false;
#ifdef _WIN32
                    overlay_alive = tracker && tracker->overlay_process_info.hProcess != nullptr;
#else
                    overlay_alive = tracker && tracker->overlay_pid > 0;
#endif
                    // Not when the overlay runs detached: that one is still on screen, so there's
                    // nothing to re-spawn and the apply flag would only raise a stale warning.
                    if (app_settings.enable_overlay && !overlay_alive && !overlay_instance_is_held()) {
                        SDL_SetAtomicInt(&g_apply_button_clicked, 1);
                    }
                    tracker->quit_popup_active = false;
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::IsItemHovered()) {
                    char tooltip_buf[128];
                    snprintf(tooltip_buf, sizeof(tooltip_buf),
                             "Go back and save your changes before exiting.\n"
                             "You can also press 'ESCAPE'.");
                    ImGui::SetTooltip("%s", tooltip_buf);
                }

                ImGui::EndPopup();
            }

            // --- Detached Overlay Popup ---
            // Apply changed something the overlay only reads at startup, but the overlay isn't our
            // child process, so it has to be restarted by hand.
            if (external_overlay_warning) {
                ImGui::OpenPopup("Overlay Restart Required##external");
                external_overlay_warning = false;
            } {
                ImVec2 external_overlay_center = ImGui::GetMainViewport()->GetCenter();
                ImGui::SetNextWindowPos(external_overlay_center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            }
            ImGui::SetNextWindowSizeConstraints(ImVec2(500, 0), ImVec2(FLT_MAX, FLT_MAX));
            if (ImGui::BeginPopupModal("Overlay Restart Required##external", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
                ImGui::TextWrapped("%s", external_overlay_warning_msg);
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                bool enter_pressed = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter);
                bool esc_pressed = ImGui::IsKeyPressed(ImGuiKey_Escape);
                if (ImGui::Button("OK") || enter_pressed || esc_pressed) {
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::IsItemHovered()) {
                    char tooltip_buf[128];
                    snprintf(tooltip_buf, sizeof(tooltip_buf),
                             "Dismiss this message.\n"
                             "You can also press 'ENTER' or 'ESCAPE'.");
                    ImGui::SetTooltip("%s", tooltip_buf);
                }

                ImGui::EndPopup();
            }

            // --- Co-op Template Mismatch Popup ---
            if (coop_template_mismatch) {
                ImGui::OpenPopup("Template Mismatch##coop");
                coop_template_mismatch = false;
            } {
                ImVec2 mismatch_center = ImGui::GetMainViewport()->GetCenter();
                ImGui::SetNextWindowPos(mismatch_center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            }
            ImGui::SetNextWindowSizeConstraints(ImVec2(450, 0), ImVec2(FLT_MAX, FLT_MAX));
            if (ImGui::BeginPopupModal("Template Mismatch##coop", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
                ImGui::Text("Could not join the lobby.");
                ImGui::Spacing();
                ImGui::TextWrapped("%s", coop_mismatch_msg);
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                bool enter_pressed = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter);
                bool esc_pressed = ImGui::IsKeyPressed(ImGuiKey_Escape);
                if (ImGui::Button("OK") || enter_pressed || esc_pressed) {
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::IsItemHovered()) {
                    char tooltip_buf[128];
                    snprintf(tooltip_buf, sizeof(tooltip_buf),
                             "Dismiss this message.\n"
                             "You can also press 'ENTER' or 'ESCAPE'.");
                    ImGui::SetTooltip("%s", tooltip_buf);
                }

                ImGui::EndPopup();
            }

            // --- Auto-Update Modal (download / extract / restart with a live progress bar) ---
            {
                int update_stage = SDL_GetAtomicInt(&g_update_worker.stage);

                if (g_update_modal_should_open) {
                    ImGui::OpenPopup("Advancely Update##autoupdate");
                    g_update_modal_should_open = false;
                }

                // Keep the modal open while busy: an Escape-close would orphan the in-progress
                // update and leave the launched updater script waiting on a process that never exits.
                bool update_stage_is_busy = (update_stage == UPDATE_STAGE_DOWNLOADING ||
                                             update_stage == UPDATE_STAGE_EXTRACTING ||
                                             update_stage == UPDATE_STAGE_APPLYING ||
                                             update_stage == UPDATE_STAGE_DONE);
                if (update_stage_is_busy && !ImGui::IsPopupOpen("Advancely Update##autoupdate")) {
                    ImGui::OpenPopup("Advancely Update##autoupdate");
                }

                if (update_stage != UPDATE_STAGE_NONE) {
                    ImVec2 update_center = ImGui::GetMainViewport()->GetCenter();
                    ImGui::SetNextWindowPos(update_center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
                    ImGui::SetNextWindowSizeConstraints(ImVec2(520, 0), ImVec2(FLT_MAX, FLT_MAX));

                    if (ImGui::BeginPopupModal("Advancely Update##autoupdate", nullptr,
                                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
                        if (update_stage == UPDATE_STAGE_PROMPT) {
                            // Wrap paragraphs at a fixed width so the auto-resized popup stays tidy.
                            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 540.0f);

                            if (strcmp(ADVANCELY_VERSION, g_latest_known_version) == 0) {
                                // Only reachable through --update, which forces the prompt while up to date.
                                ImGui::TextUnformatted("Advancely is already up to date. You can reinstall it below.");
                            } else {
                                ImGui::TextUnformatted("A new version of Advancely is available!");
                            }
                            ImGui::Spacing();
                            ImGui::Text("Your version:    %s", ADVANCELY_VERSION);
                            ImGui::Text("Latest version:  %s", g_latest_known_version);
                            ImGui::Spacing();

                            ImGui::SeparatorText("Protect Your Modified Templates");
                            ImGui::TextUnformatted(
                                "The updater replaces official template files. To protect your changes, "
                                "use the Template Editor BEFORE updating:");
                            ImGui::Spacing();

                            ImGui::Bullet();
                            ImGui::SameLine();
                            ImGui::TextUnformatted("If you only changed DISPLAY NAMES:");
                            ImGui::Indent();
                            ImGui::TextUnformatted(
                                "Use the 'Copy Language' feature to create a new language file. This keeps your "
                                "names safe while letting the template's structure receive updates.");
                            ImGui::Unindent();
                            ImGui::Spacing();

                            ImGui::Bullet();
                            ImGui::SameLine();
                            ImGui::TextUnformatted("If you changed GOALS, ICONS, or functionality:");
                            ImGui::Indent();
                            ImGui::TextUnformatted(
                                "Use the 'Copy Template' feature to create a separate version with a unique name "
                                "or optional flag (e.g. '_custom'). Your copy will not be overwritten.");
                            ImGui::Unindent();
                            ImGui::Spacing();

                            ImGui::SeparatorText("What the Update Changes");
                            ImGui::TextUnformatted("KEEPS your settings.json and _notes.txt files.");
#if defined(__APPLE__)
                            ImGui::TextUnformatted(
                                "REPLACES the app bundle and libraries (.dylib), plus the default templates, "
                                "icons, fonts, gui and reference_files in your "
                                "'~/Library/Application Support/Advancely' folder.");
#else
                            ImGui::TextUnformatted(
                                "REPLACES the main executable, libraries (.dll, .dylib, .so), and official files in "
                                "the 'resources' folder (fonts, icons, templates, reference_files, etc.).");
#endif
                            ImGui::Spacing();

                            ImGui::SeparatorText("Options");
                            ImGui::BulletText("%s", "Update Now: Install the new version now.");
                            ImGui::BulletText("%s", "What's New?: View the release notes of the latest version online.");
                            ImGui::BulletText("%s",
                                              "View My Templates: Open your local templates folder to make backups.");
                            ImGui::BulletText("%s", "View Official Templates: View official templates online.");
                            ImGui::BulletText("%s", "Later: Skip updating until the next restart.");
                            ImGui::Spacing();

                            ImGui::Separator();
                            ImGui::Spacing();
                            ImGui::TextUnformatted("Would you like to install it now?");
                            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f),
                                               "Do NOT close Advancely during the update process!");

                            ImGui::PopTextWrapPos();
                            ImGui::Spacing();
                            ImGui::Separator();
                            ImGui::Spacing();

                            if (ImGui::Button("Update Now")) {
                                // Saved so the post-update run can show the release notes.
                                FILE *url_file = fopen("update_url.txt", "w");
                                if (url_file) {
                                    fputs(g_pending_release_url, url_file);
                                    fclose(url_file);
                                    log_message(LOG_INFO, "[UPDATE] Release URL saved to update_url.txt.\n");
                                }

                                if (get_executable_path(g_update_worker.exe_path, sizeof(g_update_worker.exe_path))) {
                                    SDL_SetAtomicInt(&g_update_worker.progress, 0);
                                    SDL_SetAtomicInt(&g_update_worker.stage, UPDATE_STAGE_DOWNLOADING);
                                    g_update_worker.thread = SDL_CreateThread(update_worker_fn, "AdvancelyUpdate",
                                                                              &g_update_worker);
                                    if (!g_update_worker.thread) {
                                        log_message(LOG_ERROR, "[UPDATE] Failed to start update worker thread.\n");
                                        snprintf(g_update_worker.fail_reason, sizeof(g_update_worker.fail_reason),
                                                 "Could not start the update process.");
                                        SDL_SetAtomicInt(&g_update_worker.stage, UPDATE_STAGE_FAILED);
                                    }
                                } else {
                                    snprintf(g_update_worker.fail_reason, sizeof(g_update_worker.fail_reason),
                                             "Could not find the application path to update.");
                                    SDL_SetAtomicInt(&g_update_worker.stage, UPDATE_STAGE_FAILED);
                                }
                            }
                            if (ImGui::IsItemHovered()) {
                                char tooltip_buf[128];
                                snprintf(tooltip_buf, sizeof(tooltip_buf),
                                         "Download and install the new version now.");
                                ImGui::SetTooltip("%s", tooltip_buf);
                            }

                            ImGui::SameLine();
                            if (ImGui::Button("What's New?")) {
                                update_open_path(g_pending_release_url[0] != '\0'
                                                     ? g_pending_release_url
                                                     : "https://github.com/LNXSeus/Advancely/releases/latest");
                            }
                            if (ImGui::IsItemHovered()) {
                                char tooltip_buf[160];
                                snprintf(tooltip_buf, sizeof(tooltip_buf),
                                         "View the release notes of the latest version online.");
                                ImGui::SetTooltip("%s", tooltip_buf);
                            }

                            ImGui::SameLine();
                            if (ImGui::Button("View My Templates")) {
                                char templates_path[MAX_PATH_LENGTH];
                                snprintf(templates_path, sizeof(templates_path), "%s/templates", get_resources_path());
                                update_open_path(templates_path);
                            }
                            if (ImGui::IsItemHovered()) {
                                char tooltip_buf[160];
                                snprintf(tooltip_buf, sizeof(tooltip_buf),
                                         "Open your local templates folder to back up modified files first.");
                                ImGui::SetTooltip("%s", tooltip_buf);
                            }

                            ImGui::SameLine();
                            if (ImGui::Button("View Official Templates")) {
                                update_open_path("https://github.com/LNXSeus/Advancely#Officially-Added-Templates");
                            }
                            if (ImGui::IsItemHovered()) {
                                char tooltip_buf[128];
                                snprintf(tooltip_buf, sizeof(tooltip_buf), "View the official templates online.");
                                ImGui::SetTooltip("%s", tooltip_buf);
                            }

                            ImGui::SameLine();
                            if (ImGui::Button("Later")) {
                                SDL_SetAtomicInt(&g_update_worker.stage, UPDATE_STAGE_NONE);
                                ImGui::CloseCurrentPopup();
                            }
                            if (ImGui::IsItemHovered()) {
                                char tooltip_buf[128];
                                snprintf(tooltip_buf, sizeof(tooltip_buf), "Skip updating until the next restart.");
                                ImGui::SetTooltip("%s", tooltip_buf);
                            }
                        } else if (update_stage == UPDATE_STAGE_DOWNLOADING ||
                                   update_stage == UPDATE_STAGE_EXTRACTING ||
                                   update_stage == UPDATE_STAGE_APPLYING) {
                            const char *stage_label =
                                    update_stage == UPDATE_STAGE_DOWNLOADING
                                        ? "Step 1/3: Downloading update..."
                                        : update_stage == UPDATE_STAGE_EXTRACTING
                                              ? "Step 2/3: Extracting files..."
                                              : "Step 3/3: Preparing restart...";
                            ImGui::TextUnformatted(stage_label);
                            ImGui::Spacing();

                            float frac = (float) SDL_GetAtomicInt(&g_update_worker.progress) / 1000.0f;
                            ImGui::ProgressBar(frac, ImVec2(480, 0));
                            ImGui::Spacing();
                            ImGui::TextUnformatted("Please do not close Advancely during the update.");
                        } else if (update_stage == UPDATE_STAGE_DONE) {
                            // Join the worker and exit so the launched updater script can take over.
                            if (g_update_worker.thread) {
                                SDL_WaitThread(g_update_worker.thread, nullptr);
                                g_update_worker.thread = nullptr;
                            }
                            ImGui::TextUnformatted(
                                "Update ready. Advancely will now close and restart automatically...");
                            is_running = false;
                            ImGui::CloseCurrentPopup();
                        } else if (update_stage == UPDATE_STAGE_FAILED) {
                            if (g_update_worker.thread) {
                                SDL_WaitThread(g_update_worker.thread, nullptr);
                                g_update_worker.thread = nullptr;
                            }
                            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Update failed");
                            ImGui::Spacing();
                            ImGui::TextWrapped("%s", g_update_worker.fail_reason);
                            ImGui::Spacing();
                            ImGui::Separator();
                            ImGui::Spacing();
                            if (ImGui::Button("Close")) {
                                SDL_SetAtomicInt(&g_update_worker.stage, UPDATE_STAGE_NONE);
                                ImGui::CloseCurrentPopup();
                            }
                        }

                        ImGui::EndPopup();
                    }
                }
            }

            PROFILE_BEGIN(imgui_render, "imgui_render");
            ImGui::Render();
            PROFILE_END(imgui_render);

            PROFILE_BEGIN(skin_pump, "skin_cache_pump");
            skin_cache_pump();
            PROFILE_END(skin_pump);

            PROFILE_BEGIN(sdl_clear, "sdl_render_clear");
            SDL_SetRenderDrawColor(tracker->renderer, (Uint8) (app_settings.tracker_bg_color.r),
                                   (Uint8) (app_settings.tracker_bg_color.g), (Uint8) (app_settings.tracker_bg_color.b),
                                   (Uint8) (app_settings.tracker_bg_color.a));
            SDL_RenderClear(tracker->renderer);
            PROFILE_END(sdl_clear);

            ImDrawData *draw_data = ImGui::GetDrawData();

            // Draw calls and vertices explain the cost of the submission below: a draw command is
            // emitted per texture switch, so an icon-heavy map racks them up quickly.
            if (g_profiler_enabled && draw_data) {
                int draw_calls = 0;
                for (const ImDrawList *cmd_list: draw_data->CmdLists) draw_calls += cmd_list->CmdBuffer.Size;
                profiler_count_n("imgui draw calls", draw_calls);
                profiler_count_n("imgui vertices", draw_data->TotalVtxCount);
            }

            PROFILE_BEGIN(sdl_draw, "sdl_render_draw_data");
            ImGui_ImplSDLRenderer3_RenderDrawData(draw_data, tracker->renderer);
            PROFILE_END(sdl_draw);

            PROFILE_BEGIN(sdl_present, "sdl_render_present");
            SDL_RenderPresent(tracker->renderer);
            PROFILE_END(sdl_present);

            profiler_frame_end();

            // --- Frame limiting ---
            const float frame_time = (float) SDL_GetTicks() - (float) current_time;
            if (frame_time < frame_target_time) {
                SDL_Delay((Uint32) (frame_target_time - frame_time));
            }
        }
        // Joined before the tracker is torn down: the poller only touches its own state and the
        // logger, but it must not outlive either.
        instance_poller_stop();
        profiler_shutdown();
        exit_status = preset_key_list_incomplete ? EXIT_FAILURE : EXIT_SUCCESS;
    }

    // Ensure the overlay process is terminated when the main app exits
    bool overlay_is_running = false;
#ifdef _WIN32
    overlay_is_running = tracker && tracker->overlay_process_info.hProcess != nullptr;
#else
    overlay_is_running = tracker && tracker->overlay_pid > 0;
#endif
    if (overlay_is_running) {
        log_message(LOG_INFO, "[MAIN] Requesting overlay process to shut down...\n");

        // 1. Set the shutdown flag using shared memory
        if (tracker && tracker->p_shared_data) {
#ifdef _WIN32
            DWORD wait_result = WaitForSingleObject(tracker->h_mutex, 1000); // Wait up to 1 sec
            if (wait_result == WAIT_OBJECT_0) {
#else
                if (sem_wait(tracker->mutex) == 0) {
#endif
                tracker->p_shared_data->shutdown_requested = true;
#ifdef _WIN32
                ReleaseMutex(tracker->h_mutex);
#else
                sem_post(tracker->mutex);
#endif
            }
        }

        // 2. Wait for a moment for the process to close on its own
#ifdef _WIN32
        WaitForSingleObject(tracker->overlay_process_info.hProcess, 500); // Wait 0.5 sec
        CloseHandle(tracker->overlay_process_info.hProcess);
        CloseHandle(tracker->overlay_process_info.hThread);
#else
        // Give it 1 second to shut down gracefully via the shared memory flag
        sleep(1);
        // If it's still alive, force-kill it
        if (kill(tracker->overlay_pid, 0) == 0) {
            log_message(LOG_INFO, "[MAIN] Overlay still running after grace period, sending SIGTERM.\n");
            kill(tracker->overlay_pid, SIGTERM);
            // Wait briefly for it to handle the signal, then SIGKILL if still alive
            usleep(300000); // 0.3 seconds
            if (kill(tracker->overlay_pid, 0) == 0) {
                log_message(LOG_INFO, "[MAIN] Overlay did not respond to SIGTERM, sending SIGKILL.\n");
                kill(tracker->overlay_pid, SIGKILL);
            }
            waitpid(tracker->overlay_pid, nullptr, WNOHANG);
        }
#endif
    } else if (tracker && tracker->p_shared_data && overlay_instance_is_held()) {
        // An overlay running as its own process isn't ours to kill, but it reads shared memory that
        // is about to be torn down, so ask it to close the same graceful way and give it a moment.
        log_message(LOG_INFO, "[MAIN] Requesting the detached overlay process to shut down...\n");
#ifdef _WIN32
        if (WaitForSingleObject(tracker->h_mutex, 1000) == WAIT_OBJECT_0) {
            tracker->p_shared_data->shutdown_requested = true;
            ReleaseMutex(tracker->h_mutex);
        }
#else
        if (sem_wait(tracker->mutex) == 0) {
            tracker->p_shared_data->shutdown_requested = true;
            sem_post(tracker->mutex);
        }
#endif
        SDL_Delay(500);
    }

    // IPC CLEANUP

    log_message(LOG_INFO, "[IPC] Cleaning up shared memory and mutex.\n");
    if (tracker && tracker->p_shared_data) {
#ifdef _WIN32
        UnmapViewOfFile(tracker->p_shared_data);
        CloseHandle(tracker->h_map_file);
        CloseHandle(tracker->h_mutex);
#else
        munmap(tracker->p_shared_data, sizeof(SharedData));
        close(tracker->shm_fd);
        shm_unlink(SHARED_MEM_NAME);
        sem_close(tracker->mutex);
        sem_unlink(MUTEX_NAME);
#endif
    }

    if (dmon_initialized) {
        dmon_deinit();
    }
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();

    // Cleanup global logo texture
    if (g_logo_texture) {
        SDL_DestroyTexture(g_logo_texture);
    }

    skin_cache_shutdown();

    // Release every OS-level hotkey before SDL_Quit, so the combinations go back to the system
    // even when the process is torn down by the auto-updater restart.
    global_hotkeys_shutdown();

    // Join the ghost-username worker before the co-op mutexes it locks are destroyed.
    tracker_shutdown_ghost_name_resolver();

    // Shut down co-op networking before SDL_Quit
    coop_net_shutdown(&coop_ctx);
    g_coop_ctx = nullptr;

    tracker_free(&tracker, &app_settings);
    SDL_Quit(); // This is ONCE for all windows

    // Close logger at the end
    log_close();

    // One happy path
    return exit_status;
}
