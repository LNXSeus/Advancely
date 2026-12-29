// Copyright (c) 2026 LNXSeus. All Rights Reserved.
//
// This project is proprietary software. You are granted a license to use the software as-is.
// You may not copy, distribute, modify, reverse-engineer, maintain a fork, or use this software
// or its source code in any way without the express written permission of the copyright holder.
//
// Created by Linus on 27.06.2025.
//

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <vector>

#include "settings_utils.h"

#include "logger.h"
#include "file_utils.h" // has the cJSON_from_file function
#include "path_utils.h"
#include "global_event_handler.h"
#include "main.h"
#include "format_utils.h"
#include "coop_net.h" // g_coop_ctx for ghost-player prune exemption
#include "template_scanner.h" // run_completion_has_goal_set for the template-driven Compact default

// Define the actual constant values for the colors here in the .cpp file.
const ColorRGBA DEFAULT_TRACKER_BG_COLOR = {13, 17, 23, 255};
const ColorRGBA DEFAULT_OVERLAY_BG_COLOR = {0, 80, 255, 255};
const ColorRGBA DEFAULT_TEXT_COLOR = {255, 255, 255, 255};
const ColorRGBA DEFAULT_OVERLAY_TEXT_COLOR = {255, 255, 255, 255};

// UI Colors
const ColorRGBA DEFAULT_UI_TEXT_COLOR = {255, 255, 255, 255}; // ImGuiCol_Text
const ColorRGBA DEFAULT_UI_WINDOW_BG_COLOR = {15, 15, 15, 240}; // ImGuiCol_WindowBg
const ColorRGBA DEFAULT_UI_FRAME_BG_COLOR = {41, 74, 122, 138}; // ImGuiCol_FrameBg
const ColorRGBA DEFAULT_UI_FRAME_BG_HOVERED_COLOR = {66, 150, 250, 102}; // ImGuiCol_FrameBgHovered
const ColorRGBA DEFAULT_UI_FRAME_BG_ACTIVE_COLOR = {66, 150, 250, 171}; // ImGuiCol_FrameBgActive
const ColorRGBA DEFAULT_UI_TITLE_BG_ACTIVE_COLOR = {41, 74, 122, 255}; // ImGuiCol_TitleBgActive
const ColorRGBA DEFAULT_UI_BUTTON_COLOR = {66, 150, 250, 102}; // ImGuiCol_Button
const ColorRGBA DEFAULT_UI_BUTTON_HOVERED_COLOR = {66, 150, 250, 255}; // ImGuiCol_ButtonHovered
const ColorRGBA DEFAULT_UI_BUTTON_ACTIVE_COLOR = {15, 135, 250, 255}; // ImGuiCol_ButtonActive
const ColorRGBA DEFAULT_UI_HEADER_COLOR = {66, 150, 250, 79}; // ImGuiCol_Header
const ColorRGBA DEFAULT_UI_HEADER_HOVERED_COLOR = {66, 150, 250, 204}; // ImGuiCol_HeaderHovered
const ColorRGBA DEFAULT_UI_HEADER_ACTIVE_COLOR = {66, 150, 250, 255}; // ImGuiCol_HeaderActive
const ColorRGBA DEFAULT_UI_CHECK_MARK_COLOR = {66, 150, 250, 255}; // ImGuiCol_CheckMark

// Define the array of section names
const char *TRACKER_SECTION_NAMES[SECTION_COUNT] = {
    "Counters",
    "Advancements",
    "Recipes",
    "Unlocks",
    "Statistics",
    "Custom Goals",
    "Multi-Stage Goals",
    "Post-Run Statistics"
};

const int TRACKER_SECTION_DEFAULT_ORDER[SECTION_COUNT] = {
    SECTION_COUNTERS,
    SECTION_ADVANCEMENTS,
    SECTION_RECIPES,
    SECTION_UNLOCKS,
    SECTION_STATS,
    SECTION_POST_RUN_STATS,
    SECTION_CUSTOM,
    SECTION_MULTISTAGE
};

const char *VERSION_STRINGS[] = {
#define X(e, s) s,
    VERSION_LIST
#undef X
};
const int VERSION_STRINGS_COUNT = sizeof(VERSION_STRINGS) / sizeof(char *);

static const char *overlay_text_align_to_string(OverlayProgressTextAlignment align) {
    switch (align) {
        case OVERLAY_PROGRESS_TEXT_ALIGN_CENTER: return "center";
        case OVERLAY_PROGRESS_TEXT_ALIGN_RIGHT: return "right";
        case OVERLAY_PROGRESS_TEXT_ALIGN_LEFT:
        default: return "left";
    }
}

static OverlayProgressTextAlignment string_to_overlay_text_align(const char *str) {
    if (!str) return OVERLAY_PROGRESS_TEXT_ALIGN_LEFT;
    if (strcmp(str, "center") == 0) return OVERLAY_PROGRESS_TEXT_ALIGN_CENTER;
    if (strcmp(str, "right") == 0) return OVERLAY_PROGRESS_TEXT_ALIGN_RIGHT;
    return OVERLAY_PROGRESS_TEXT_ALIGN_LEFT;
}

static const char *network_mode_to_string(NetworkMode mode) {
    switch (mode) {
        case NETWORK_HOST: return "host";
        case NETWORK_RECEIVER: return "receiver";
        case NETWORK_SINGLEPLAYER:
        default: return "singleplayer"; // Singleplayer is default
    }
}

static NetworkMode string_to_network_mode(const char *str) {
    if (!str) return NETWORK_SINGLEPLAYER;
    if (strcmp(str, "host") == 0) return NETWORK_HOST;
    if (strcmp(str, "receiver") == 0) return NETWORK_RECEIVER;
    return NETWORK_SINGLEPLAYER; // Fallback
}

static const char *coop_transport_to_string(CoopTransport t) {
    switch (t) {
        case COOP_TRANSPORT_DIRECT: return "direct";
        case COOP_TRANSPORT_RELAY:
        default: return "relay";
    }
}

static CoopTransport string_to_coop_transport(const char *str) {
    if (!str) return DEFAULT_COOP_TRANSPORT;
    if (strcmp(str, "direct") == 0) return COOP_TRANSPORT_DIRECT;
    return COOP_TRANSPORT_RELAY;
}

static const char *coop_stat_merge_to_string(CoopStatMerge mode) {
    switch (mode) {
        case COOP_STAT_CUMULATIVE: return "cumulative";
        case COOP_STAT_HIGHEST:
        default: return "highest";
    }
}

static CoopStatMerge string_to_coop_stat_merge(const char *str) {
    if (!str) return DEFAULT_COOP_STAT_MERGE;
    if (strcmp(str, "cumulative") == 0) return COOP_STAT_CUMULATIVE;
    return COOP_STAT_HIGHEST;
}

static const char *coop_stat_checkbox_to_string(CoopStatCheckbox mode) {
    switch (mode) {
        case COOP_STAT_CHECKBOX_HOST_ONLY: return "host_only";
        case COOP_STAT_CHECKBOX_ANY_PLAYER:
        default: return "any_player";
    }
}

static CoopStatCheckbox string_to_coop_stat_checkbox(const char *str) {
    if (!str) return DEFAULT_COOP_STAT_CHECKBOX;
    if (strcmp(str, "host_only") == 0) return COOP_STAT_CHECKBOX_HOST_ONLY;
    return COOP_STAT_CHECKBOX_ANY_PLAYER;
}

static const char *coop_custom_goal_mode_to_string(CoopCustomGoalMode mode) {
    switch (mode) {
        case COOP_CUSTOM_HOST_ONLY: return "host_only";
        case COOP_CUSTOM_ANY_PLAYER:
        default: return "any_player";
    }
}

static CoopCustomGoalMode string_to_coop_custom_goal_mode(const char *str) {
    if (!str) return DEFAULT_COOP_CUSTOM_GOAL_MODE;
    if (strcmp(str, "host_only") == 0) return COOP_CUSTOM_HOST_ONLY;
    return COOP_CUSTOM_ANY_PLAYER;
}

static const char *coop_face_corner_to_string(CoopFaceCorner c) {
    switch (c) {
        case COOP_FACE_CORNER_TOP_RIGHT: return "top_right";
        case COOP_FACE_CORNER_BOTTOM_LEFT: return "bottom_left";
        case COOP_FACE_CORNER_BOTTOM_RIGHT:
        default: return "bottom_right";
    }
}

static CoopFaceCorner string_to_coop_face_corner(const char *str) {
    if (!str) return DEFAULT_COOP_FACE_CORNER;
    if (strcmp(str, "top_right") == 0) return COOP_FACE_CORNER_TOP_RIGHT;
    if (strcmp(str, "bottom_left") == 0) return COOP_FACE_CORNER_BOTTOM_LEFT;
    return COOP_FACE_CORNER_BOTTOM_RIGHT;
}

// Helper Prototypes for Loading/Saving
static cJSON *get_or_create_object(cJSON *parent, const char *key) {
    cJSON *obj = cJSON_GetObjectItem(parent, key);
    if (!obj) {
        obj = cJSON_AddObjectToObject(parent, key);
    }
    return obj;
}

// Per-UUID helpers for custom_progress / stat_progress_override.
// Legacy schema: { "goal_root": value, ... }
// New schema:    { "<uuid>": { "goal_root": value, ... }, ... }
// If legacy primitive children are found, they are moved under `migration_uuid`.
// Returns the subobject for `uuid` (created if missing). Returns nullptr on bad input.
cJSON *settings_get_player_progress_subobj(cJSON *parent_obj, const char *uuid,
                                           const char *migration_uuid) {
    if (!parent_obj || !uuid || uuid[0] == '\0') return nullptr;

    // Migrate primitive (legacy-flat) children into migration_uuid's subtree.
    if (migration_uuid && migration_uuid[0] != '\0') {
        cJSON *mig_target = nullptr;
        cJSON *child = parent_obj->child;
        while (child) {
            cJSON *next = child->next;
            if (!cJSON_IsObject(child) && child->string) {
                if (!mig_target) {
                    mig_target = cJSON_GetObjectItem(parent_obj, migration_uuid);
                    if (!cJSON_IsObject(mig_target)) {
                        cJSON_DeleteItemFromObject(parent_obj, migration_uuid);
                        mig_target = cJSON_AddObjectToObject(parent_obj, migration_uuid);
                    }
                }
                cJSON *detached = cJSON_DetachItemViaPointer(parent_obj, child);
                if (detached) {
                    cJSON_AddItemToObject(mig_target, detached->string, detached);
                }
            }
            child = next;
        }
    }

    cJSON *sub = cJSON_GetObjectItem(parent_obj, uuid);
    if (!cJSON_IsObject(sub)) {
        cJSON_DeleteItemFromObject(parent_obj, uuid);
        sub = cJSON_AddObjectToObject(parent_obj, uuid);
    }
    return sub;
}

void settings_prune_stale_coop_progress(const AppSettings *settings) {
    if (!settings || settings->coop_player_count <= 0) return;

    cJSON *root = cJSON_from_file(get_settings_file_path());
    if (!root) return;

    const char *sections[] = {"custom_progress", "stat_progress_override"};
    bool changed = false;

    for (int s = 0; s < 2; s++) {
        cJSON *section = cJSON_GetObjectItem(root, sections[s]);
        if (!cJSON_IsObject(section)) continue;

        cJSON *child = section->child;
        while (child) {
            cJSON *next = child->next;
            const char *uuid_key = child->string;
            if (uuid_key && cJSON_IsObject(child)) {
                bool in_roster = false;
                for (int i = 0; i < settings->coop_player_count; i++) {
                    if (strcmp(uuid_key, settings->coop_players[i].uuid) == 0) {
                        in_roster = true;
                        break;
                    }
                }
                // Exempt ghost players: a disconnected / not-in-lobby player still
                // on disk is a live contributor, not a stale removed roster entry.
                if (!in_roster && g_coop_ctx) {
                    SDL_LockMutex(g_coop_ctx->lobby_mutex);
                    for (int i = 0; i < g_coop_ctx->ghost_player_count; i++) {
                        if (strcmp(uuid_key, g_coop_ctx->ghost_players[i].uuid) == 0) {
                            in_roster = true;
                            break;
                        }
                    }
                    SDL_UnlockMutex(g_coop_ctx->lobby_mutex);
                }
                if (!in_roster) {
                    cJSON_DeleteItemFromObject(section, uuid_key);
                    changed = true;
                    log_message(LOG_INFO, "[COOP] Pruned stale UUID '%s' from %s in settings.json\n",
                                uuid_key, sections[s]);
                }
            }
            child = next;
        }
    }

    if (changed) {
        SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
        cJSON_write_to_file_atomic(get_settings_file_path(), root);
    }
    cJSON_Delete(root);
}

/**
 * @brief Loads a window rect from a cJSON object and uses defaults if rect struct is empty: e.g., WindowRect rect = {}
 * @param parent Parent cJSON object
 * @param key Key of the rect
 * @param rect Rect struct
 * @param default_rect Default rect
 * @return True when default values were used, false otherwise
 */
static bool load_window_rect(cJSON *parent, const char *key, WindowRect *rect, const WindowRect *default_rect) {
    bool default_used = false;
    cJSON *obj = cJSON_GetObjectItem(parent, key);
    if (!obj) return true; // Object itself is missing so using defaults

    // Use default values if -1 and return true when default values were used
    const cJSON *x = cJSON_GetObjectItem(obj, "x");
    if (cJSON_IsNumber(x) && x->valueint != -1) rect->x = x->valueint;
    else {
        rect->x = default_rect->x;
        default_used = true;
    }

    const cJSON *y = cJSON_GetObjectItem(obj, "y");
    if (cJSON_IsNumber(y) && y->valueint != -1) rect->y = y->valueint;
    else {
        rect->y = default_rect->y;
        default_used = true;
    }

    const cJSON *w = cJSON_GetObjectItem(obj, "w");
    if (cJSON_IsNumber(w) && w->valueint != -1) rect->w = w->valueint;
    else {
        rect->w = default_rect->w;
        default_used = true;
    }

    const cJSON *h = cJSON_GetObjectItem(obj, "h");
    if (cJSON_IsNumber(h) && h->valueint != -1) rect->h = h->valueint;
    else {
        rect->h = default_rect->h;
        default_used = true;
    }

    return default_used;
}

/**
 * @brief Loads a color from a cJSON object and uses defaults if color struct is empty: e.g., ColorRGBA color = {}
 * @param parent Parent cJSON object
 * @param key Key of the color
 * @param color Color struct
 * @param default_color Default color
 * @return True when default values were used, false otherwise
 */
static bool load_color(cJSON *parent, const char *key, ColorRGBA *color, const ColorRGBA *default_color) {
    bool default_used = false;
    cJSON *obj = cJSON_GetObjectItem(parent, key);
    if (!obj) return true; // Object itself is missing so using defaults

    // Use default values if -1 and return true when default values were used
    const cJSON *r = cJSON_GetObjectItem(obj, "r");
    if (cJSON_IsNumber(r)) color->r = (Uint8) r->valueint;
    else {
        color->r = default_color->r;
        default_used = true;
    }

    const cJSON *g = cJSON_GetObjectItem(obj, "g");
    if (cJSON_IsNumber(g)) color->g = (Uint8) g->valueint;
    else {
        color->g = default_color->g;
        default_used = true;
    }

    const cJSON *b = cJSON_GetObjectItem(obj, "b");
    if (cJSON_IsNumber(b)) color->b = (Uint8) b->valueint;
    else {
        color->b = default_color->b;
        default_used = true;
    }

    const cJSON *a = cJSON_GetObjectItem(obj, "a");
    if (cJSON_IsNumber(a)) color->a = (Uint8) a->valueint;
    else {
        color->a = default_color->a;
        default_used = true;
    }

    return default_used;
}

/**
 * @brief Save a window rect to the settings.json
 * @param parent Parent cJSON object
 * @param key Key of the rect
 * @param rect Rect struct
 */
static void save_window_rect(cJSON *parent, const char *key, const WindowRect *rect) {
    cJSON *obj = get_or_create_object(parent, key);
    cJSON_DeleteItemFromObject(obj, "x");
    cJSON_AddItemToObject(obj, "x", cJSON_CreateNumber(rect->x));

    cJSON_DeleteItemFromObject(obj, "y");
    cJSON_AddItemToObject(obj, "y", cJSON_CreateNumber(rect->y));

    cJSON_DeleteItemFromObject(obj, "w");
    cJSON_AddItemToObject(obj, "w", cJSON_CreateNumber(rect->w));

    cJSON_DeleteItemFromObject(obj, "h");
    cJSON_AddItemToObject(obj, "h", cJSON_CreateNumber(rect->h));
}

/**
 * @brief Save a color to the settings.json
 * @param parent Parent cJSON object
 * @param key Key of the color
 * @param color Color struct
 */
static void save_color(cJSON *parent, const char *key, const ColorRGBA *color) {
    cJSON *obj = get_or_create_object(parent, key);
    cJSON_DeleteItemFromObject(obj, "r");
    cJSON_AddItemToObject(obj, "r", cJSON_CreateNumber(color->r));
    cJSON_DeleteItemFromObject(obj, "g");
    cJSON_AddItemToObject(obj, "g", cJSON_CreateNumber(color->g));
    cJSON_DeleteItemFromObject(obj, "b");
    cJSON_AddItemToObject(obj, "b", cJSON_CreateNumber(color->b));
    cJSON_DeleteItemFromObject(obj, "a");
    cJSON_AddItemToObject(obj, "a", cJSON_CreateNumber(color->a));
}

MC_Version settings_get_version_from_string(const char *version_str) {
    if (version_str == nullptr) return MC_VERSION_UNKNOWN;

    // Loop through the map to find a matching string
    for (int i = 0; i < VERSION_STRINGS_COUNT; i++) {
        if (strcmp(version_str, VERSION_STRINGS[i]) == 0) {
            return (MC_Version) i; // Cast index to enum type
        }
    }

    // Return if no match was found (shouldn't happen as it's a drop-down menu)
    return MC_VERSION_UNKNOWN;
}

bool settings_hermes_enabled(const AppSettings *settings) {
    if (!settings || !settings->using_hermes) return false;
    const MC_Version version = settings_get_version_from_string(settings->version_str);
    return version != MC_VERSION_UNKNOWN && version >= MC_VERSION_1_14;
}

// Fills out[COMPACT_COUNTER_TYPE_COUNT] (indexed by OverlayCompactCounterType) with each Compact
// counter category's completed/total and a version-correct label. total == 0 marks a category not
// present. The rules mirror the tracker's section separators with the hiding mode set to "Show All":
// Advancements vs Achievements naming, recipes and recipe-criteria only on 1.12+, advancement-criteria
// excludes recipe-criteria, legacy hidden single-criterion helper stats (<= 1.6.4) excluded from the
// stat count. Shared by the Compact settings UI (presence + labels) and the overlay renderer (counts)
// so they never drift.
// `hidden_rule` picks which totals these are. Null: template-"hidden" goals still count, i.e. the
// real totals the panel shows (all 80 advancements, even if some are hidden from the item rows).
// The settings: hidden goals are left out, matching what can actually pop into the pop-out stack.
// Criteria and sub-stats of a hidden goal follow only the Criteria / Sub-Stats box (criterion_is_hidden,
// sub_stat_is_hidden), not the goal's own box; a hidden criterion inside a VISIBLE
// advancement still counts, because the criteria totals are pre-grouped aggregates (the stack's type
// list only offers the whole-goal types, so this never surfaces there).
void compact_compute_type_counters(const TemplateData *td, MC_Version version, CompactCounter *out,
                                   const AppSettings *hidden_rule) {
    for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) {
        out[i].label[0] = '\0';
        out[i].completed = 0;
        out[i].total = 0;
    }
    if (!td) return;
    bool modern = (version >= MC_VERSION_1_12);

    // Advancements / Achievements (non-recipe) and their criteria; recipes and recipe criteria split out.
    int adv_done = 0, adv_total = 0, adv_crit_done = 0, adv_crit_total = 0;
    int rec_done = 0, rec_total = 0, rec_crit_done = 0, rec_crit_total = 0;
    for (int i = 0; i < td->advancement_count; i++) {
        const TrackableCategory *a = td->advancements[i];
        if (!a) continue;
        bool goal_shown = !goal_is_hidden(a->is_hidden, hidden_rule, adv_hidden_type(a));
        bool crits_shown = !goal_is_hidden(a->is_hidden, hidden_rule, OVERLAY_HIDDEN_CRITERIA);
        if (a->is_recipe) {
            if (goal_shown) {
                rec_total++;
                if (a->done) rec_done++;
            }
            if (crits_shown) {
                rec_crit_done += a->completed_criteria_count;
                rec_crit_total += a->criteria_progress_total;
            }
        } else {
            if (goal_shown) {
                adv_total++;
                if (a->done) adv_done++;
            }
            if (crits_shown) {
                adv_crit_done += a->completed_criteria_count;
                adv_crit_total += a->criteria_progress_total;
            }
        }
    }

    CompactCounter *adv = &out[COMPACT_COUNTER_ADVANCEMENTS];
    snprintf(adv->label, sizeof(adv->label), "%s", modern ? "Advancements" : "Achievements");
    adv->completed = adv_done;
    adv->total = adv_total;

    if (modern) {
        CompactCounter *rec = &out[COMPACT_COUNTER_RECIPES];
        snprintf(rec->label, sizeof(rec->label), "Recipes");
        rec->completed = rec_done;
        rec->total = rec_total;

        CompactCounter *rc = &out[COMPACT_COUNTER_RECIPE_CRITERIA];
        snprintf(rc->label, sizeof(rc->label), "Rcp. Criteria");
        rc->completed = rec_crit_done;
        rc->total = rec_crit_total;
    }

    CompactCounter *crit = &out[COMPACT_COUNTER_CRITERIA];
    snprintf(crit->label, sizeof(crit->label), "%s Criteria", modern ? "Adv." : "Ach.");
    crit->completed = adv_crit_done;
    crit->total = adv_crit_total;

    // Stat categories and their sub-stats (skip only the legacy hidden single-criterion helper stats
    // on <= 1.6.4, which aren't real goals; template-hidden stats still count).
    int stat_done = 0, stat_total = 0, sub_done = 0, sub_total = 0;
    for (int i = 0; i < td->stat_count; i++) {
        const TrackableCategory *s = td->stats[i];
        if (!s) continue;
        if (version <= MC_VERSION_1_6_4 && s->criteria_count == 1 && s->criteria[0] && s->criteria[0]->goal == 0)
            continue;
        if (s->is_post_run) continue;
        if (!goal_is_hidden(s->is_hidden, hidden_rule, OVERLAY_HIDDEN_STATS)) {
            stat_total++;
            if (s->done) stat_done++;
        }
        // Sub-stats only exist for multi-stat categories (template "Multi-Stat Category" checked). A
        // single stat's lone synthetic criterion is not a sub-stat and must not count here.
        if (!s->is_single_stat_category) {
            for (int j = 0; j < s->criteria_count; j++) {
                const TrackableItem *sub_stat = s->criteria[j];
                if (!sub_stat) continue;
                if (sub_stat_is_hidden(s, sub_stat, hidden_rule)) continue;
                sub_total++;
                if (sub_stat->done) sub_done++;
            }
        }
    }
    CompactCounter *stats = &out[COMPACT_COUNTER_STATS];
    snprintf(stats->label, sizeof(stats->label), "Statistics");
    stats->completed = stat_done;
    stats->total = stat_total;

    CompactCounter *sub = &out[COMPACT_COUNTER_SUB_STATS];
    snprintf(sub->label, sizeof(sub->label), "Sub-Stats");
    sub->completed = sub_done;
    sub->total = sub_total;

    int unl_done = 0, unl_total = 0;
    for (int i = 0; i < td->unlock_count; i++) {
        const TrackableItem *u = td->unlocks[i];
        if (!u) continue;
        if (goal_is_hidden(u->is_hidden, hidden_rule, OVERLAY_HIDDEN_UNLOCKS)) continue;
        unl_total++;
        if (u->done) unl_done++;
    }
    CompactCounter *unl = &out[COMPACT_COUNTER_UNLOCKS];
    snprintf(unl->label, sizeof(unl->label), "Unlocks");
    unl->completed = unl_done;
    unl->total = unl_total;

    int custom_done = 0, custom_total = 0;
    for (int i = 0; i < td->custom_goal_count; i++) {
        const TrackableItem *c = td->custom_goals[i];
        if (!c) continue;
        if (goal_is_hidden(c->is_hidden, hidden_rule, OVERLAY_HIDDEN_CUSTOM)) continue;
        custom_total++;
        if (c->done) custom_done++;
    }
    CompactCounter *cus = &out[COMPACT_COUNTER_CUSTOM];
    snprintf(cus->label, sizeof(cus->label), "Custom Goals");
    cus->completed = custom_done;
    cus->total = custom_total;

    int ms_done = 0, ms_total = 0;
    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        const MultiStageGoal *g = td->multi_stage_goals[i];
        if (!g) continue;
        if (goal_is_hidden(g->is_hidden, hidden_rule, OVERLAY_HIDDEN_MULTISTAGE)) continue;
        ms_total++;
        if (g->current_stage >= g->stage_count - 1) ms_done++;
    }
    CompactCounter *ms = &out[COMPACT_COUNTER_MULTISTAGE];
    snprintf(ms->label, sizeof(ms->label), "MS-Goals");
    ms->completed = ms_done;
    ms->total = ms_total;

    int cnt_done = 0, cnt_total = 0;
    for (int i = 0; i < td->counter_goal_count; i++) {
        const CounterGoal *c = td->counter_goals[i];
        if (!c) continue;
        if (goal_is_hidden(c->is_hidden, hidden_rule, OVERLAY_HIDDEN_COUNTERS)) continue;
        cnt_total++;
        if (c->done) cnt_done++;
    }
    CompactCounter *cnt = &out[COMPACT_COUNTER_COUNTERS];
    snprintf(cnt->label, sizeof(cnt->label), "Counters");
    cnt->completed = cnt_done;
    cnt->total = cnt_total;

    // Every goal type and criterion above added together.
    CompactCounter *tasks = &out[COMPACT_COUNTER_TASKS];
    snprintf(tasks->label, sizeof(tasks->label), "Tasks");
    for (int i = 0; i < COMPACT_COUNTER_TASKS; i++) {
        tasks->completed += out[i].completed;
        tasks->total += out[i].total;
    }
}

// Drops any selected individual goals that aren't present in the loaded template. Shared by the
// panel-cycle and pop-out-stack item lists (identical presence rules). A goal hidden in the template
// counts as absent UNLESS the "Show Hidden Goals" overlay option brings its type back, so a hidden
// goal the user deliberately selected isn't silently dropped while that option is on.
static void prune_compact_items(const TemplateData *td, CompactCycleItem *items, int *count,
                                const AppSettings *settings) {
    if (!items || !count) return;
    if (!td) {
        *count = 0;
        return;
    }
    int kept = 0;
    for (int i = 0; i < *count; i++) {
        const CompactCycleItem *ci = &items[i];
        bool present = false;
        switch (ci->kind) {
            case COMPACT_COUNTER_CRITERIA: // complex advancement (recipes are their own kind)
            case COMPACT_COUNTER_RECIPE_CRITERIA: {
                // complex recipe
                bool want_recipe = (ci->kind == COMPACT_COUNTER_RECIPE_CRITERIA);
                for (int j = 0; j < td->advancement_count && !present; j++) {
                    const TrackableCategory *a = td->advancements[j];
                    if (a && a->is_recipe == want_recipe && a->criteria_count > 0 &&
                        adv_has_shown_criterion(a, settings) &&
                        strcmp(a->root_name, ci->root_name) == 0)
                        present = true;
                }
                break;
            }
            case COMPACT_COUNTER_STATS: // simple (single-value) stat: targeted (goal>0) or open-ended (goal -1)
                for (int j = 0; j < td->stat_count && !present; j++) {
                    const TrackableCategory *s = td->stats[j];
                    if (s && s->is_single_stat_category && !s->is_post_run &&
                        !goal_is_hidden(s->is_hidden, settings, OVERLAY_HIDDEN_STATS) &&
                        s->criteria_count >= 1 &&
                        s->criteria[0] && (s->criteria[0]->goal > 0 || s->criteria[0]->goal == -1) &&
                        strcmp(s->root_name, ci->root_name) == 0)
                        present = true;
                }
                break;
            case COMPACT_COUNTER_SUB_STATS: // multi-stat (complex stat category)
                for (int j = 0; j < td->stat_count && !present; j++) {
                    const TrackableCategory *s = td->stats[j];
                    if (s && !s->is_single_stat_category && !s->is_post_run &&
                        multi_stat_has_shown_sub_stat(s, settings) &&
                        strcmp(s->root_name, ci->root_name) == 0)
                        present = true;
                }
                break;
            case COMPACT_COUNTER_CUSTOM:
                for (int j = 0; j < td->custom_goal_count && !present; j++) {
                    const TrackableItem *c = td->custom_goals[j];
                    if (c && !goal_is_hidden(c->is_hidden, settings, OVERLAY_HIDDEN_CUSTOM) &&
                        strcmp(c->root_name, ci->root_name) == 0)
                        present = true;
                }
                break;
            case COMPACT_COUNTER_MULTISTAGE:
                for (int j = 0; j < td->multi_stage_goal_count && !present; j++) {
                    const MultiStageGoal *g = td->multi_stage_goals[j];
                    if (g && !goal_is_hidden(g->is_hidden, settings, OVERLAY_HIDDEN_MULTISTAGE) &&
                        strcmp(g->root_name, ci->root_name) == 0)
                        present = true;
                }
                break;
            case COMPACT_COUNTER_COUNTERS:
                for (int j = 0; j < td->counter_goal_count && !present; j++) {
                    const CounterGoal *c = td->counter_goals[j];
                    if (c && !goal_is_hidden(c->is_hidden, settings, OVERLAY_HIDDEN_COUNTERS) &&
                        strcmp(c->root_name, ci->root_name) == 0)
                        present = true;
                }
                break;
            default:
                break;
        }
        if (present) {
            if (kept != i) items[kept] = items[i];
            kept++;
        }
    }
    *count = kept;
}

void settings_prune_compact_cycle_items(AppSettings *settings, const TemplateData *td) {
    if (!settings) return;
    prune_compact_items(td, settings->compact_cycle_items, &settings->compact_cycle_item_count, settings);
    settings_compact_cycle_order_normalize(settings); // Close the gaps the dropped items left.
}

void settings_compact_cycle_order_normalize(AppSettings *settings) {
    if (!settings) return;

    // A deselected entry never keeps an order, so re-selecting it later puts it at the end.
    if (!settings->compact_cycle_run_counter) settings->compact_cycle_run_counter_order = 0;
    if (!settings->compact_cycle_run_percent) settings->compact_cycle_run_percent_order = 0;
    for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++)
        if (!settings->compact_cycle_type[i]) settings->compact_cycle_type_order[i] = 0;

    // Every selected entry, gathered in the legacy display order (progress text, then the type
    // counts in enum order, then the individual goals): that is where the ones without an order
    // yet belong, which keeps a settings.json written before ordering existed looking the same.
    int *slots[2 + COMPACT_COUNTER_TYPE_COUNT + MAX_COMPACT_CYCLE_ITEMS];
    int slot_count = 0;
    if (settings->compact_cycle_run_counter) slots[slot_count++] = &settings->compact_cycle_run_counter_order;
    if (settings->compact_cycle_run_percent) slots[slot_count++] = &settings->compact_cycle_run_percent_order;
    for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++)
        if (settings->compact_cycle_type[i]) slots[slot_count++] = &settings->compact_cycle_type_order[i];
    for (int i = 0; i < settings->compact_cycle_item_count && i < MAX_COMPACT_CYCLE_ITEMS; i++)
        slots[slot_count++] = &settings->compact_cycle_items[i].order;

    // Ordered entries first, by the order they were selected in; the unordered ones keep their
    // legacy positions behind them. Stable, so equal keys never shuffle between frames.
    std::stable_sort(slots, slots + slot_count, [](const int *a, const int *b) {
        int ka = (*a > 0) ? *a : INT_MAX;
        int kb = (*b > 0) ? *b : INT_MAX;
        return ka < kb;
    });

    for (int i = 0; i < slot_count; i++) *slots[i] = i + 1;
}

bool settings_default_compact_progress_text(AppSettings *settings, const TemplateData *td) {
    if (!settings || !td || settings->compact_cycle_customized) return false;
    if (settings->compact_cycle_item_count > 0 || settings->compact_cycle_run_percent) return false;
    for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++)
        if (i != COMPACT_COUNTER_ADVANCEMENTS && settings->compact_cycle_type[i]) return false;
    bool adv_only = settings->compact_cycle_type[COMPACT_COUNTER_ADVANCEMENTS] && !settings->compact_cycle_run_counter;
    bool counter_only = !settings->compact_cycle_type[COMPACT_COUNTER_ADVANCEMENTS] &&
                        settings->compact_cycle_run_counter;
    if (!adv_only && !counter_only) return false;

    bool custom_labelled = run_completion_has_goal_set(&td->run_completion) &&
                           td->completion_label[0] != '\0';
    if (custom_labelled == counter_only) return false;
    settings->compact_cycle_type[COMPACT_COUNTER_ADVANCEMENTS] = !custom_labelled;
    settings->compact_cycle_run_counter = custom_labelled;
    settings_compact_cycle_order_normalize(settings);
    return true;
}

bool settings_default_compact_stack_complex(AppSettings *settings, const TemplateData *td) {
    if (!settings || !td || settings->compact_stack_customized) return false;

    // Every complex (non-recipe) advancement the stack can show, with the same rule
    // prune_compact_items uses, so the prune never fights this default
    std::vector<const char *> wanted;
    for (int i = 0; i < td->advancement_count; i++) {
        const TrackableCategory *a = td->advancements[i];
        if (a && !a->is_recipe && a->criteria_count > 0 && adv_has_shown_criterion(a, settings))
            wanted.push_back(a->root_name);
    }

    // Already exactly that set, in that order: nothing to do
    std::vector<const char *> current;
    for (int i = 0; i < settings->compact_stack_item_count; i++)
        if (settings->compact_stack_items[i].kind == COMPACT_COUNTER_CRITERIA)
            current.push_back(settings->compact_stack_items[i].root_name);
    if (current.size() == wanted.size()) {
        bool same = true;
        for (size_t i = 0; i < wanted.size() && same; i++)
            if (strcmp(current[i], wanted[i]) != 0) same = false;
        if (same) return false;
    }

    // Rebuild: keep every other kind's items, then append the complex advancements
    int kept = 0;
    for (int i = 0; i < settings->compact_stack_item_count; i++) {
        if (settings->compact_stack_items[i].kind == COMPACT_COUNTER_CRITERIA) continue;
        if (kept != i) settings->compact_stack_items[kept] = settings->compact_stack_items[i];
        kept++;
    }
    for (size_t i = 0; i < wanted.size() && kept < MAX_COMPACT_CYCLE_ITEMS; i++) {
        CompactCycleItem *ci = &settings->compact_stack_items[kept++];
        ci->kind = COMPACT_COUNTER_CRITERIA;
        strncpy(ci->root_name, wanted[i], sizeof(ci->root_name) - 1);
        ci->root_name[sizeof(ci->root_name) - 1] = '\0';
        ci->order = 0;
    }
    settings->compact_stack_item_count = kept;
    return true;
}

bool compact_type_has_progress(OverlayCompactCounterType kind) {
    return kind == COMPACT_COUNTER_STATS || kind == COMPACT_COUNTER_SUB_STATS ||
           kind == COMPACT_COUNTER_CUSTOM || kind == COMPACT_COUNTER_MULTISTAGE ||
           kind == COMPACT_COUNTER_COUNTERS;
}

const char *const OVERLAY_HIDDEN_TYPE_KEYS[OVERLAY_HIDDEN_TYPE_COUNT] = {
    "overlay_show_hidden_advancements",
    "overlay_show_hidden_recipes",
    "overlay_show_hidden_criteria",
    "overlay_show_hidden_stats",
    "overlay_show_hidden_sub_stats",
    "overlay_show_hidden_post_run_stats",
    "overlay_show_hidden_post_run_sub_stats",
    "overlay_show_hidden_unlocks",
    "overlay_show_hidden_custom_goals",
    "overlay_show_hidden_multi_stage_goals",
    "overlay_show_hidden_counters",
};

bool overlay_template_has_row1_icons(const TemplateData *td, const AppSettings *hidden_rule) {
    if (!td) return false;
    for (int i = 0; i < td->advancement_count; i++) {
        const TrackableCategory *cat = td->advancements[i];
        if (adv_has_shown_criterion(cat, hidden_rule)) return true;
    }
    for (int i = 0; i < td->stat_count; i++) {
        const TrackableCategory *cat = td->stats[i];
        if (cat->is_single_stat_category || cat->hide_substats_in_row1 || cat->is_post_run) continue;
        for (int j = 0; j < cat->criteria_count; j++) {
            if (sub_stat_is_hidden(cat, cat->criteria[j], hidden_rule)) continue;
            return true;
        }
    }
    return false;
}

void settings_prune_compact_stack_items(AppSettings *settings, const TemplateData *td) {
    if (!settings) return;
    prune_compact_items(td, settings->compact_stack_items, &settings->compact_stack_item_count, settings);
}

PathMode settings_get_path_mode_from_string(const char *mode_str) {
    if (mode_str && strcmp(mode_str, "manual") == 0) return PATH_MODE_MANUAL;
    if (mode_str && strcmp(mode_str, "instance") == 0) return PATH_MODE_INSTANCE;
    if (mode_str && strcmp(mode_str, "fixed_world") == 0) return PATH_MODE_FIXED_WORLD;
    return PATH_MODE_AUTO;
}

/**
 * @brief Formats and combines a category and flag into a user-friendly display name.
 * e.g., "all_advancements" + "_optimized" -> "All Advancements - Optimized"
 * This is used to pre-fill the "Display Category" setting in the settings menu.
 * @param category The internal category name (e.g., "all_advancements").
 * @param flag The internal optional flag (e.g., "_optimized").
 * @param out_buffer The buffer to write the formatted string into.
 * @param buffer_size The size of the output buffer.
 */
static void generate_display_category_name(const char *category, const char *flag, char *out_buffer,
                                           size_t buffer_size) {
    if (!out_buffer || buffer_size == 0) return;

    char formatted_category[MAX_PATH_LENGTH];
    format_category_string(category, formatted_category, sizeof(formatted_category)); // Use the provided function

    if (flag && flag[0] != '\0') {
        char formatted_flag[MAX_PATH_LENGTH];
        format_category_string(flag, formatted_flag, sizeof(formatted_flag)); // Use the provided function again
        snprintf(out_buffer, buffer_size, "%s - %s", formatted_category, formatted_flag);
    } else {
        strncpy(out_buffer, formatted_category, buffer_size - 1);
        out_buffer[buffer_size - 1] = '\0';
    }
}

// ------------------- HOTKEY HELPERS -------------------

const char *hotkey_binding_slot_key(const HotkeyBinding *hb, HotkeySlot slot) {
    if (!hb) return "None";
    switch (slot) {
        case HOTKEY_SLOT_INCREMENT: return hb->increment_key;
        case HOTKEY_SLOT_DECREMENT: return hb->decrement_key;
        case HOTKEY_SLOT_TOGGLE: return hb->toggle_key;
        default: return "None";
    }
}

Uint16 hotkey_binding_slot_mods(const HotkeyBinding *hb, HotkeySlot slot) {
    if (!hb) return HOTKEY_MOD_NONE;
    switch (slot) {
        case HOTKEY_SLOT_INCREMENT: return hb->increment_mods;
        case HOTKEY_SLOT_DECREMENT: return hb->decrement_mods;
        case HOTKEY_SLOT_TOGGLE: return hb->toggle_mods;
        default: return HOTKEY_MOD_NONE;
    }
}

const char *hotkey_slot_name(HotkeySlot slot) {
    switch (slot) {
        case HOTKEY_SLOT_INCREMENT: return "Increment";
        case HOTKEY_SLOT_DECREMENT: return "Decrement";
        case HOTKEY_SLOT_TOGGLE: return "Toggle";
        default: return "";
    }
}

const char *hotkey_mods_to_prefix(Uint16 mods, char *buf, size_t buf_size) {
    if (!buf || buf_size == 0) return "";
    buf[0] = '\0';
    if (mods == HOTKEY_MOD_NONE) return buf;

#ifdef __APPLE__
    const char *alt_label = "Option";
    const char *ctrl_label = "Cmd"; // Command triggers these bindings on macOS, so it is what we name
#else
    const char *alt_label = "Alt";
    const char *ctrl_label = "Ctrl";
#endif

    // Fixed order so the same combo always renders identically, regardless of press order.
    size_t len = 0;
    const char *parts[3] = {nullptr, nullptr, nullptr};
    int part_count = 0;
    if (mods & HOTKEY_MOD_CTRL) parts[part_count++] = ctrl_label;
    if (mods & HOTKEY_MOD_ALT) parts[part_count++] = alt_label;
    if (mods & HOTKEY_MOD_SHIFT) parts[part_count++] = "Shift";

    for (int i = 0; i < part_count; i++) {
        int written = snprintf(buf + len, buf_size - len, "%s+", parts[i]);
        if (written <= 0 || (size_t) written >= buf_size - len) break;
        len += (size_t) written;
    }
    return buf;
}

bool hotkey_key_is_macro_function_key(const char *key_name) {
    if (!key_name || key_name[0] != 'F') return false;
    const char *digits = key_name + 1;
    if (digits[0] == '\0') return false;
    int number = 0;
    for (const char *p = digits; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        number = number * 10 + (*p - '0');
        if (number > 24) return false;
    }
    return number >= 13 && number <= 24;
}

bool hotkey_slot_is_reserved(const char *key_name, Uint16 mods, char *out_reason, size_t reason_size) {
    if (out_reason && reason_size > 0) out_reason[0] = '\0';
    if (!key_name || key_name[0] == '\0' || strcmp(key_name, "None") == 0) return false;

    // Ctrl+F focuses the tracker's search box in handle_global_events(). That handler is
    // independent of the counter hotkeys, so binding the same combo would do both at once.
    // Keep this in sync with the shortcuts handled there.
    // On macOS Cmd and Ctrl share HOTKEY_MOD_CTRL, so this also covers Cmd+Ctrl+F (fullscreen).
    if ((mods & HOTKEY_MOD_CTRL) && strcmp(key_name, "F") == 0) {
        if (out_reason && reason_size > 0) {
#ifdef __APPLE__
            snprintf(out_reason, reason_size,
                     "cannot use Cmd+F or Cmd+Ctrl+F, which are reserved for the search box and macOS fullscreen");
#else
            snprintf(out_reason, reason_size,
                     "cannot use Ctrl+F, which Advancely reserves for the search box");
#endif
        }
        return true;
    }

    return false;
}

bool hotkey_global_slot_is_valid(const char *key_name, Uint16 mods, char *out_reason, size_t reason_size) {
    if (out_reason && reason_size > 0) out_reason[0] = '\0';

    // An unbound slot never blocks anything.
    if (!key_name || key_name[0] == '\0' || strcmp(key_name, "None") == 0) return true;

    if (hotkey_slot_is_reserved(key_name, mods, out_reason, reason_size)) return false;

    // A missing modifier is allowed, it is only worth a warning. See
    // hotkey_global_slot_is_bare().
    return true;
}

bool hotkey_global_slot_is_bare(const char *key_name, Uint16 mods, char *out_warning, size_t warning_size) {
    if (out_warning && warning_size > 0) out_warning[0] = '\0';

    if (!key_name || key_name[0] == '\0' || strcmp(key_name, "None") == 0) return false;

    // F13-F24 are safe bare because no other application binds them and no keyboard sends them
    // by accident.
    if (hotkey_key_is_macro_function_key(key_name)) return false;

    // Shift on its own does not help: it still leaves the plain character reachable by the key
    // alone, so the binding keeps swallowing it everywhere.
    if ((mods & (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT)) != 0) return false;

    if (out_warning && warning_size > 0) {
#ifdef __APPLE__
        const char *mod_names = "Cmd or Option";
#else
        const char *mod_names = "Ctrl or Alt";
#endif
        if (mods & HOTKEY_MOD_SHIFT) {
            snprintf(out_warning, warning_size,
                     "only adds Shift: other programs see that as a capital letter. Use %s instead.",
                     mod_names);
        } else {
            snprintf(out_warning, warning_size,
                     "has no %s: a single key is riskier than a combination, it also fires while you type.",
                     mod_names);
        }
    }
    return true;
}

Uint16 hotkey_mods_from_sdl(SDL_Keymod sdl_mods) {
    Uint16 mods = HOTKEY_MOD_NONE;
    if (sdl_mods & SDL_KMOD_CTRL) mods |= HOTKEY_MOD_CTRL;
#ifdef __APPLE__
    // Command is what macOS uses where the other systems use Control, and the shortcuts here have
    // always accepted it, so it maps onto the same bit rather than one of its own.
    if (sdl_mods & SDL_KMOD_GUI) mods |= HOTKEY_MOD_CTRL;
#endif
    if (sdl_mods & SDL_KMOD_SHIFT) mods |= HOTKEY_MOD_SHIFT;
    if (sdl_mods & SDL_KMOD_ALT) mods |= HOTKEY_MOD_ALT;
    return mods;
}

// ------------------- ADVANCELY APP HOTKEYS -------------------

const char *APP_HOTKEY_GROUP_NAMES[APP_HOTKEY_GROUP_COUNT] = {
    "Tracker Window",
    "Settings Window",
    "Overlay Window",
    "Template Editor",
    "Visual Layout Editor"
};

const char *APP_HOTKEY_GROUP_TOOLTIPS[APP_HOTKEY_GROUP_COUNT] = {
    // Tracker Window
    "Shortcuts that work on the main tracker window, the one showing the map of goals.\n"
    "The window toggles also fire while the settings or template editor windows are focused,\n"
    "so the editor can be opened and closed from anywhere.\n"
    "The View menu toggles (camera lock, layout lock, manual layout) instead need the tracker\n"
    "map itself to be focused, since they use plain keys that belong to whatever is focused.",
    // Settings Window
    "Shortcuts for this settings window. They only fire while it is focused, which is why\n"
    "they may reuse keys the template editor already claims.",
    // Overlay Window
    "Shortcuts for the streaming overlay. They only fire while the overlay window itself is\n"
    "focused, never from the tracker, so OBS captures are never disturbed by a stray key.",
    // Template Editor
    "Shortcuts for the template editor window, covering list navigation, saving and reverting.\n"
    "They only fire while the editor is focused.",
    // Visual Layout Editor
    "Shortcuts for visual layout editing, where goals are dragged around the map by hand.\n"
    "They only fire while an editing session is running, so plain letters like W, A, S and D\n"
    "are safe to use here.\n"
    "Two movement keys can be held at once, which moves the selection diagonally."
};

const AppHotkeyDef APP_HOTKEY_DEFS[APP_HOTKEY_COUNT] = {
#define X(enum_id, json_id, def_key, def_mods, ctx, grp, label, desc) \
    {json_id, def_key, (Uint16) (def_mods), (Uint16) (ctx), grp, label, desc},
    APP_HOTKEY_LIST(X)
#undef X
};

void app_hotkeys_set_defaults(AppSettings *settings) {
    if (!settings) return;
    for (int i = 0; i < APP_HOTKEY_COUNT; i++) {
        AppHotkey *hk = &settings->app_hotkeys[i];
        memset(hk, 0, sizeof(*hk));
        strncpy(hk->key, APP_HOTKEY_DEFS[i].default_key, sizeof(hk->key) - 1);
        hk->key[sizeof(hk->key) - 1] = '\0';
        hk->mods = APP_HOTKEY_DEFS[i].default_mods;
    }
}

bool app_hotkeys_different(const AppSettings *a, const AppSettings *b) {
    if (!a || !b) return false;
    for (int i = 0; i < APP_HOTKEY_COUNT; i++) {
        if (strcmp(a->app_hotkeys[i].key, b->app_hotkeys[i].key) != 0 ||
            a->app_hotkeys[i].mods != b->app_hotkeys[i].mods) {
            return true;
        }
    }
    return false;
}

bool app_hotkey_matches(const AppSettings *settings, AppHotkeyAction action,
                        SDL_Keycode key, Uint16 held_mods) {
    if (!settings || action < 0 || action >= APP_HOTKEY_COUNT) return false;
    const AppHotkey *hk = &settings->app_hotkeys[action];
    if (hk->key[0] == '\0' || strcmp(hk->key, "None") == 0) return false;
    if (held_mods != hk->mods) return false;
    return SDL_GetKeyFromName(hk->key) == key;
}

const char *app_hotkey_display_label(const AppHotkey *hk, char *buf, size_t buf_size) {
    if (!buf || buf_size == 0) return "";
    if (!hk || hk->key[0] == '\0' || strcmp(hk->key, "None") == 0) {
        snprintf(buf, buf_size, "None");
        return buf;
    }

    // The stored name already is the keycap the user presses, so it needs no translation.
    char mod_prefix[64];
    hotkey_mods_to_prefix(hk->mods, mod_prefix, sizeof(mod_prefix));
    snprintf(buf, buf_size, "%s%s", mod_prefix, hk->key);
    return buf;
}

// ------------------- SETTINGS UTILS -------------------

void settings_set_defaults(AppSettings *settings) {
    // Make sure to add any new default values here and to the tooltip in settings_render_gui()
    // Set safe defaults first -> defined in settings_utils.h
    strncpy(settings->version_str, DEFAULT_VERSION, sizeof(settings->version_str) - 1);
    settings->version_str[sizeof(settings->version_str) - 1] = '\0';

    // Default display version to the template version
    strncpy(settings->display_version_str, DEFAULT_VERSION, sizeof(settings->display_version_str) - 1);
    settings->display_version_str[sizeof(settings->display_version_str) - 1] = '\0';

    settings->path_mode = DEFAULT_PATH_MODE;
    settings->manual_saves_path[0] = '\0';
    settings->fixed_world_path[0] = '\0';
    strncpy(settings->category, DEFAULT_CATEGORY, sizeof(settings->category) - 1);
    settings->category[sizeof(settings->category) - 1] = '\0';

    strncpy(settings->optional_flag, DEFAULT_OPTIONAL_FLAG, sizeof(settings->optional_flag) - 1);
    settings->optional_flag[sizeof(settings->optional_flag) - 1] = '\0';

    // Format the default display name
    generate_display_category_name(settings->category, settings->optional_flag,
                                   settings->category_display_name, sizeof(settings->category_display_name));

    settings->lang_flag[0] = '\0';
    settings->layout_flag[0] = '\0';

    // Set the default section order
    for (int i = 0; i < SECTION_COUNT; i++) {
        settings->section_order[i] = TRACKER_SECTION_DEFAULT_ORDER[i];
    }
    settings->hotkey_count = 0;
    memset(settings->hotkeys, 0, sizeof(settings->hotkeys));
    app_hotkeys_set_defaults(settings);

    // New visual/general defaults
    settings->enable_overlay = DEFAULT_ENABLE_OVERLAY;
    settings->using_stats_per_world_legacy = DEFAULT_USING_STATS_PER_WORLD_LEGACY;
    settings->using_hermes = DEFAULT_USING_HERMES;
    settings->fps = DEFAULT_FPS;
    settings->overlay_fps = DEFAULT_OVERLAY_FPS;
    settings->tracker_always_on_top = DEFAULT_TRACKER_ALWAYS_ON_TOP;
    settings->overlay_render_mode = DEFAULT_OVERLAY_RENDER_MODE;
    settings->overlay_page_interval = DEFAULT_OVERLAY_PAGE_INTERVAL;
    settings->overlay_page_align = DEFAULT_OVERLAY_PAGE_ALIGN;
    strncpy(settings->compact_panel_path, DEFAULT_COMPACT_PANEL_PATH, sizeof(settings->compact_panel_path) - 1);
    settings->compact_panel_path[sizeof(settings->compact_panel_path) - 1] = '\0';
    settings->compact_panel_inset_left = DEFAULT_COMPACT_PANEL_INSET;
    settings->compact_panel_inset_right = DEFAULT_COMPACT_PANEL_INSET;
    settings->compact_panel_inset_top = DEFAULT_COMPACT_PANEL_INSET;
    settings->compact_panel_inset_bottom = DEFAULT_COMPACT_PANEL_INSET;
    settings->compact_panel_pixel_scale = DEFAULT_COMPACT_PANEL_PIXEL_SCALE;
    settings->compact_panel_padding = DEFAULT_COMPACT_PANEL_PADDING;
    settings->compact_panel_align = DEFAULT_COMPACT_PANEL_ALIGN;
    settings->compact_panel_text_align = DEFAULT_COMPACT_PANEL_TEXT_ALIGN;
    settings->compact_panel_goal_icon = DEFAULT_COMPACT_PANEL_GOAL_ICON;
    settings->compact_use_overlay_names = DEFAULT_COMPACT_USE_OVERLAY_NAMES;
    strncpy(settings->compact_label_font_name, DEFAULT_COMPACT_LABEL_FONT,
            sizeof(settings->compact_label_font_name) - 1);
    settings->compact_label_font_name[sizeof(settings->compact_label_font_name) - 1] = '\0';
    strncpy(settings->compact_count_font_name, DEFAULT_COMPACT_COUNT_FONT,
            sizeof(settings->compact_count_font_name) - 1);
    settings->compact_count_font_name[sizeof(settings->compact_count_font_name) - 1] = '\0';
    strncpy(settings->compact_stack_font_name, DEFAULT_COMPACT_STACK_FONT,
            sizeof(settings->compact_stack_font_name) - 1);
    settings->compact_stack_font_name[sizeof(settings->compact_stack_font_name) - 1] = '\0';
    settings->compact_label_font_size = DEFAULT_COMPACT_LABEL_FONT_SIZE;
    settings->compact_count_font_size = DEFAULT_COMPACT_COUNT_FONT_SIZE;
    settings->compact_stack_font_size = DEFAULT_COMPACT_STACK_FONT_SIZE;
    settings->compact_panel_line_gap = DEFAULT_COMPACT_PANEL_LINE_GAP;
    for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) {
        settings->compact_cycle_type[i] = false;
        settings->compact_cycle_type_order[i] = 0;
    }
    settings->compact_cycle_type[COMPACT_COUNTER_ADVANCEMENTS] = true; // Advancements-only by default
    settings->compact_cycle_item_count = 0;
    settings->compact_cycle_run_counter_order = 0;
    settings->compact_cycle_run_percent_order = 0;
    settings->compact_cycle_interval = DEFAULT_COMPACT_CYCLE_INTERVAL;
    settings->compact_cycle_run_counter = DEFAULT_COMPACT_CYCLE_RUN_COUNTER;
    settings->compact_cycle_run_percent = DEFAULT_COMPACT_CYCLE_RUN_PERCENT;
    settings->compact_chain_entries = DEFAULT_COMPACT_CHAIN_ENTRIES;
    strncpy(settings->compact_chain_separator, DEFAULT_COMPACT_CHAIN_SEPARATOR,
            sizeof(settings->compact_chain_separator) - 1);
    settings->compact_chain_separator[sizeof(settings->compact_chain_separator) - 1] = '\0';
    settings->compact_cycle_customized = DEFAULT_COMPACT_CYCLE_CUSTOMIZED;
    settings->compact_show_row1_icons = DEFAULT_COMPACT_SHOW_ROW1_ICONS;
    settings->compact_icon_cycle_interval = DEFAULT_COMPACT_ICON_CYCLE_INTERVAL;
    settings->compact_icon_row_gap = DEFAULT_COMPACT_ICON_ROW_GAP;
    settings->compact_row1_spacing = DEFAULT_COMPACT_ROW1_SPACING;
    settings->compact_row1_clear_animation = DEFAULT_COMPACT_ROW1_CLEAR_ANIMATION;
    settings->compact_row1_fade_enabled = DEFAULT_COMPACT_ROW1_FADE_ENABLED;
    settings->compact_row1_fade_time = DEFAULT_COMPACT_ROW1_FADE_TIME;
    settings->compact_row1_settle_time = DEFAULT_COMPACT_ROW1_SETTLE_TIME;
    settings->compact_icon_shared_size = DEFAULT_COMPACT_ICON_SHARED_SIZE;
    for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) settings->compact_stack_type[i] = false;
    settings->compact_stack_type[COMPACT_COUNTER_ADVANCEMENTS] = true; // Advancement completions pop by default
    settings->compact_stack_item_count = 0;
    settings->compact_stack_customized = false; // Complex advancements are added per template
    for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++)
        settings->compact_stack_pop_on_progress[i] = DEFAULT_COMPACT_STACK_POP_ON_PROGRESS;
    settings->compact_show_completion_markers = DEFAULT_COMPACT_SHOW_COMPLETION_MARKERS;
    settings->compact_stack_row_gap = DEFAULT_COMPACT_STACK_ROW_GAP;
    settings->compact_stack_max_lines = DEFAULT_COMPACT_STACK_MAX_LINES;
    settings->compact_stack_hold_time = DEFAULT_COMPACT_STACK_HOLD_TIME;
    settings->compact_stack_replace_enabled = DEFAULT_COMPACT_STACK_REPLACE_ENABLED;
    settings->compact_stack_replace_first_time = DEFAULT_COMPACT_STACK_REPLACE_FIRST_TIME;
    settings->compact_stack_swap_fade_time = DEFAULT_COMPACT_STACK_SWAP_FADE_TIME;
    settings->compact_stack_rise_time = DEFAULT_COMPACT_STACK_RISE_TIME;
    settings->compact_stack_fade_enabled = DEFAULT_COMPACT_STACK_FADE_ENABLED;
    settings->compact_stack_fade_time = DEFAULT_COMPACT_STACK_FADE_TIME;
    settings->compact_pop_icon_size = DEFAULT_COMPACT_POP_ICON_SIZE;
    settings->compact_stack_shared_icon_size = DEFAULT_COMPACT_STACK_SHARED_ICON_SIZE;
    settings->compact_stack_face_size = DEFAULT_COMPACT_STACK_FACE_SIZE;
    settings->compact_coop_panel_face_size = DEFAULT_COMPACT_COOP_PANEL_FACE_SIZE;
    settings->compact_coop_panel_face_offset_x = DEFAULT_COMPACT_COOP_PANEL_FACE_OFFSET_X;
    settings->compact_coop_panel_face_offset_y = DEFAULT_COMPACT_COOP_PANEL_FACE_OFFSET_Y;
    settings->overlay_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
    settings->overlay_row1_custom_scroll_speed_enabled = DEFAULT_OVERLAY_ROW_CUSTOM_SCROLL_SPEED_ENABLED;
    settings->overlay_row1_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
    settings->overlay_row2_custom_scroll_speed_enabled = DEFAULT_OVERLAY_ROW_CUSTOM_SCROLL_SPEED_ENABLED;
    settings->overlay_row2_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
    settings->overlay_row3_custom_scroll_speed_enabled = DEFAULT_OVERLAY_ROW_CUSTOM_SCROLL_SPEED_ENABLED;
    settings->overlay_row3_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
    settings->overlay_row1_freeze_enabled = DEFAULT_OVERLAY_ROW_FREEZE_ENABLED;
    settings->overlay_row1_freeze_align = DEFAULT_OVERLAY_ROW_FREEZE_ALIGN;
    settings->overlay_row2_freeze_enabled = DEFAULT_OVERLAY_ROW_FREEZE_ENABLED;
    settings->overlay_row2_freeze_align = DEFAULT_OVERLAY_ROW_FREEZE_ALIGN;
    settings->overlay_row3_freeze_enabled = DEFAULT_OVERLAY_ROW_FREEZE_ENABLED;
    settings->overlay_row3_freeze_align = DEFAULT_OVERLAY_ROW_FREEZE_ALIGN;
    settings->goal_hiding_mode = DEFAULT_GOAL_HIDING_MODE;
    settings->invert_hiding_mode = DEFAULT_INVERT_HIDING_MODE;
    settings->print_debug_status = DEFAULT_PRINT_DEBUG_STATUS;

    // Overlay Defaults
    settings->overlay_progress_text_align = DEFAULT_OVERLAY_PROGRESS_TEXT_ALIGN;
    settings->overlay_row1_spacing = DEFAULT_OVERLAY_ROW1_SPACING;
    settings->compact_row1_icon_size = DEFAULT_COMPACT_ROW1_ICON_SIZE;
    settings->overlay_row1_shared_icon_size = DEFAULT_OVERLAY_ROW1_SHARED_ICON_SIZE;
    settings->overlay_row1_icon_size = DEFAULT_OVERLAY_ROW1_ICON_SIZE;
    settings->overlay_row2_bg_size = DEFAULT_OVERLAY_ROW_BG_SIZE;
    settings->overlay_row3_bg_size = DEFAULT_OVERLAY_ROW_BG_SIZE;
    settings->overlay_shared_icon_keep_redundant = DEFAULT_OVERLAY_SHARED_ICON_KEEP_REDUNDANT;
    settings->overlay_row2_custom_spacing_enabled = DEFAULT_OVERLAY_ROW2_CUSTOM_SPACING_ENABLED;
    settings->overlay_row2_custom_spacing = DEFAULT_OVERLAY_ROW2_CUSTOM_SPACING;
    settings->overlay_row3_custom_spacing_enabled = DEFAULT_OVERLAY_ROW3_CUSTOM_SPACING_ENABLED;
    settings->overlay_row3_custom_spacing = DEFAULT_OVERLAY_ROW3_CUSTOM_SPACING;
    settings->overlay_show_row1 = DEFAULT_OVERLAY_SHOW_ROW1;
    settings->overlay_row2_show_completed = DEFAULT_OVERLAY_ROW2_SHOW_COMPLETED;
    settings->overlay_row3_show_completed = DEFAULT_OVERLAY_ROW3_SHOW_COMPLETED;
    settings->overlay_show_hidden_goals = DEFAULT_OVERLAY_SHOW_HIDDEN_GOALS;
    for (int i = 0; i < OVERLAY_HIDDEN_TYPE_COUNT; i++)
        settings->overlay_show_hidden_type[i] = DEFAULT_OVERLAY_SHOW_HIDDEN_TYPE;
    settings->overlay_custom_vertical_spacing_enabled = DEFAULT_OVERLAY_CUSTOM_VERTICAL_SPACING_ENABLED;
    settings->overlay_gap_top_to_row1 = DEFAULT_OVERLAY_GAP_TOP_TO_ROW1;
    settings->overlay_gap_row1_to_row2 = DEFAULT_OVERLAY_GAP_ROW1_TO_ROW2;
    settings->overlay_gap_row2_to_row3 = DEFAULT_OVERLAY_GAP_ROW2_TO_ROW3;
    settings->overlay_gap_row3_to_bottom = DEFAULT_OVERLAY_GAP_ROW3_TO_BOTTOM;
    settings->overlay_stat_cycle_speed = DEFAULT_OVERLAY_STAT_CYCLE_SPEED;
    settings->overlay_wrap_enabled = DEFAULT_OVERLAY_WRAP_ENABLED;
    settings->overlay_wrap_chars = DEFAULT_OVERLAY_WRAP_CHARS;
    settings->overlay_wrap_excluded_count = 0;
    settings->overlay_clear_animation = DEFAULT_OVERLAY_CLEAR_ANIMATION;
    settings->overlay_clear_fade_enabled = DEFAULT_OVERLAY_CLEAR_FADE_ENABLED;
    settings->overlay_clear_fade_time = DEFAULT_OVERLAY_CLEAR_FADE_TIME;
    settings->overlay_settle_time = DEFAULT_OVERLAY_SETTLE_TIME;

    settings->tracker_vertical_spacing = DEFAULT_TRACKER_VERTICAL_SPACING;
    settings->tracker_criteria_vertical_spacing = DEFAULT_TRACKER_CRITERIA_VERTICAL_SPACING;

    // Custom Tracker Spacing
    for (int i = 0; i < SECTION_COUNT; i++) {
        settings->tracker_section_custom_width_enabled[i] = DEFAULT_TRACKER_SECTION_CUSTOM_WIDTH_ENABLED;
        settings->tracker_section_custom_item_width[i] = DEFAULT_TRACKER_SECTION_ITEM_WIDTH;
    }

    settings->notes_use_roboto_font = DEFAULT_NOTES_USE_ROBOTO;
    settings->per_world_notes = DEFAULT_PER_WORLD_NOTES;
    settings->check_for_updates = DEFAULT_CHECK_FOR_UPDATES;
    settings->show_welcome_on_startup = DEFAULT_SHOW_WELCOME_ON_STARTUP;
    settings->launch_count = DEFAULT_LAUNCH_COUNT;
    settings->support_prompt_shown = DEFAULT_SUPPORT_PROMPT_SHOWN;
    settings->lock_category_display_name = DEFAULT_LOCK_CATEGORY_DISPLAY_NAME;

    strncpy(settings->tracker_font_name, DEFAULT_TRACKER_FONT, sizeof(settings->tracker_font_name) - 1);
    settings->tracker_font_name[sizeof(settings->tracker_font_name) - 1] = '\0';

    settings->tracker_font_size = DEFAULT_TRACKER_FONT_SIZE;
    settings->tracker_sub_font_size = DEFAULT_TRACKER_SUB_FONT_SIZE;
    settings->tracker_ui_font_size = DEFAULT_TRACKER_UI_FONT_SIZE;
    settings->tracker_ui_font_size = DEFAULT_TRACKER_UI_FONT_SIZE;
    strncpy(settings->ui_font_name, DEFAULT_UI_FONT, sizeof(settings->ui_font_name) - 1);
    settings->ui_font_name[sizeof(settings->ui_font_name) - 1] = '\0';

    settings->ui_font_size = DEFAULT_UI_FONT_SIZE;
    strncpy(settings->overlay_font_name, DEFAULT_OVERLAY_FONT, sizeof(settings->overlay_font_name) - 1);
    settings->overlay_font_name[sizeof(settings->overlay_font_name) - 1] = '\0';
    settings->overlay_progress_font_size = DEFAULT_OVERLAY_FONT_SIZE;
    settings->overlay_row_font_size = DEFAULT_OVERLAY_ROW_FONT_SIZE;

    // Default Geometry
    WindowRect default_window = {DEFAULT_WINDOW_POS, DEFAULT_WINDOW_POS, DEFAULT_WINDOW_SIZE, DEFAULT_WINDOW_SIZE};
    settings->tracker_window = default_window;
    settings->tracker_fullscreen = false;
    settings->overlay_window = default_window;

    // Default colors
    settings->tracker_bg_color = DEFAULT_TRACKER_BG_COLOR;
    settings->overlay_bg_color = DEFAULT_OVERLAY_BG_COLOR;
    settings->overlay_transparent = DEFAULT_OVERLAY_TRANSPARENT;
    settings->text_color = DEFAULT_TEXT_COLOR;
    settings->overlay_text_color = DEFAULT_OVERLAY_TEXT_COLOR;

    // Background textures
    strncpy(settings->adv_bg_path, DEFAULT_ADV_BG_PATH, sizeof(settings->adv_bg_path) - 1);
    settings->adv_bg_path[sizeof(settings->adv_bg_path) - 1] = '\0';
    strncpy(settings->adv_bg_half_done_path, DEFAULT_ADV_BG_HALF_DONE_PATH,
            sizeof(settings->adv_bg_half_done_path) - 1);
    settings->adv_bg_half_done_path[sizeof(settings->adv_bg_half_done_path) - 1] = '\0';
    strncpy(settings->adv_bg_done_path, DEFAULT_ADV_BG_DONE_PATH, sizeof(settings->adv_bg_done_path) - 1);
    settings->adv_bg_done_path[sizeof(settings->adv_bg_done_path) - 1] = '\0';
    settings->overlay_custom_bg_enabled = DEFAULT_OVERLAY_CUSTOM_BG_ENABLED;
    settings->overlay_bg_alternate_enabled = DEFAULT_OVERLAY_BG_ALTERNATE_ENABLED;
    snprintf(settings->overlay_adv_bg_path, sizeof(settings->overlay_adv_bg_path), "%s",
             DEFAULT_ADV_BG_PATH);
    snprintf(settings->overlay_adv_bg_half_done_path, sizeof(settings->overlay_adv_bg_half_done_path), "%s",
             DEFAULT_ADV_BG_HALF_DONE_PATH);
    snprintf(settings->overlay_adv_bg_done_path, sizeof(settings->overlay_adv_bg_done_path), "%s",
             DEFAULT_ADV_BG_DONE_PATH);
    snprintf(settings->overlay_adv_bg_alternate_path, sizeof(settings->overlay_adv_bg_alternate_path), "%s",
             DEFAULT_OVERLAY_ADV_BG_ALTERNATE_PATH);
    snprintf(settings->overlay_adv_bg_alternate_half_done_path,
             sizeof(settings->overlay_adv_bg_alternate_half_done_path), "%s",
             DEFAULT_OVERLAY_ADV_BG_ALTERNATE_HALF_DONE_PATH);
    snprintf(settings->overlay_adv_bg_alternate_done_path,
             sizeof(settings->overlay_adv_bg_alternate_done_path), "%s",
             DEFAULT_OVERLAY_ADV_BG_ALTERNATE_DONE_PATH);

    // Icon size and position within the background texture
    settings->adv_icon_size = DEFAULT_ADV_ICON_SIZE;
    settings->adv_icon_offset_x = DEFAULT_ADV_ICON_OFFSET_X;
    settings->adv_icon_offset_y = DEFAULT_ADV_ICON_OFFSET_Y;
    settings->tracker_shared_icon_size = DEFAULT_TRACKER_SHARED_ICON_SIZE;
    settings->tracker_shared_icon_keep_redundant = DEFAULT_TRACKER_SHARED_ICON_KEEP_REDUNDANT;

    // UI Theme Colors
    settings->ui_text_color = DEFAULT_UI_TEXT_COLOR;
    settings->ui_window_bg_color = DEFAULT_UI_WINDOW_BG_COLOR;
    settings->ui_frame_bg_color = DEFAULT_UI_FRAME_BG_COLOR;
    settings->ui_frame_bg_hovered_color = DEFAULT_UI_FRAME_BG_HOVERED_COLOR;
    settings->ui_frame_bg_active_color = DEFAULT_UI_FRAME_BG_ACTIVE_COLOR;
    settings->ui_title_bg_active_color = DEFAULT_UI_TITLE_BG_ACTIVE_COLOR;
    settings->ui_button_color = DEFAULT_UI_BUTTON_COLOR;
    settings->ui_button_hovered_color = DEFAULT_UI_BUTTON_HOVERED_COLOR;
    settings->ui_button_active_color = DEFAULT_UI_BUTTON_ACTIVE_COLOR;
    settings->ui_header_color = DEFAULT_UI_HEADER_COLOR;
    settings->ui_header_hovered_color = DEFAULT_UI_HEADER_HOVERED_COLOR;
    settings->ui_header_active_color = DEFAULT_UI_HEADER_ACTIVE_COLOR;
    settings->ui_check_mark_color = DEFAULT_UI_CHECK_MARK_COLOR;

    // LOD Defaults
    settings->lod_text_sub_threshold = DEFAULT_LOD_TEXT_SUB_THRESHOLD;
    settings->lod_text_main_threshold = DEFAULT_LOD_TEXT_MAIN_THRESHOLD;
    settings->lod_icon_detail_threshold = DEFAULT_LOD_ICON_DETAIL_THRESHOLD;
    settings->checkbox_reveal_enabled = DEFAULT_CHECKBOX_REVEAL_ENABLED;
    settings->checkbox_reveal_radius = DEFAULT_CHECKBOX_REVEAL_RADIUS;
    settings->text_reveal_enabled = DEFAULT_TEXT_REVEAL_ENABLED;

    // Scrollable List
    settings->scrollable_list_threshold = DEFAULT_SCROLLABLE_LIST_THRESHOLD;
    settings->tracker_list_scroll_speed = DEFAULT_TRACKER_LIST_SCROLL_SPEED;
    settings->tracker_list_incomplete_first = DEFAULT_TRACKER_LIST_INCOMPLETE_FIRST;

    // View State Defaults
    settings->view_pan_x = DEFAULT_TRACKER_VIEW_PAN_X;
    settings->view_pan_y = DEFAULT_TRACKER_VIEW_PAN_Y;
    settings->view_zoom = DEFAULT_TRACKER_VIEW_ZOOM;
    settings->view_locked = DEFAULT_TRACKER_VIEW_LOCKED;
    settings->view_camera_locked = DEFAULT_TRACKER_VIEW_CAMERA_LOCKED;
    settings->view_locked_width = DEFAULT_TRACKER_VIEW_LOCKED_WIDTH;
    settings->use_manual_layout = DEFAULT_TRACKER_USE_MANUAL_LAYOUT;
    settings->view_sweep_enabled = DEFAULT_TRACKER_VIEW_SWEEP_ENABLED;
    settings->template_editor_show_all_versions = DEFAULT_TEMPLATE_EDITOR_SHOW_ALL_VERSIONS;

    // Default Overlay Text Toggles
    settings->overlay_show_world = true;
    settings->overlay_show_run_details = true;
    settings->overlay_show_progress = true;
    settings->overlay_show_igt = true;
    settings->igt_unit_spacing = false;
    settings->igt_always_show_ms = false;
    settings->igt_freeze_on_completion = DEFAULT_IGT_FREEZE_ON_COMPLETION;
    settings->overlay_show_update_timer = false;
    strncpy(settings->overlay_progress_separator, "|", sizeof(settings->overlay_progress_separator) - 1);
    settings->overlay_progress_separator[sizeof(settings->overlay_progress_separator) - 1] = '\0';

    // Account Defaults
    settings->account_type = DEFAULT_ACCOUNT_TYPE;
    memset(&settings->local_player, 0, sizeof(settings->local_player));

    // Co-op Defaults
    settings->coop_enabled = DEFAULT_COOP_ENABLED;
    settings->coop_auto_accept = DEFAULT_COOP_AUTO_ACCEPT;
    settings->coop_read_all_save_files = DEFAULT_COOP_READ_ALL_SAVE_FILES;
    settings->network_mode = DEFAULT_NETWORK_MODE;
    settings->coop_transport = DEFAULT_COOP_TRANSPORT;
    settings->coop_stat_merge = DEFAULT_COOP_STAT_MERGE;
    settings->coop_stat_checkbox = DEFAULT_COOP_STAT_CHECKBOX;
    settings->coop_custom_goal_mode = DEFAULT_COOP_CUSTOM_GOAL_MODE;
    settings->coop_show_contributor_faces = DEFAULT_COOP_SHOW_FACES;
    settings->coop_face_corner = DEFAULT_COOP_FACE_CORNER;
    settings->coop_face_size = DEFAULT_COOP_FACE_SIZE;
    settings->coop_face_lod_threshold = DEFAULT_COOP_FACE_LOD_THRESHOLD;
    settings->host_ip[0] = '\0';
    settings->host_public_ip[0] = '\0';
    strncpy(settings->host_port, DEFAULT_HOST_PORT, sizeof(settings->host_port) - 1);
    settings->host_port[sizeof(settings->host_port) - 1] = '\0';
    settings->coop_player_count = 0;
    memset(settings->coop_players, 0, sizeof(settings->coop_players));
    settings->coop_adv_assignment_count = 0;
    memset(settings->coop_adv_assignments, 0, sizeof(settings->coop_adv_assignments));
}

const char *coop_get_advancement_owner(const AppSettings *settings, const char *adv_root_name) {
    if (!settings || !adv_root_name || adv_root_name[0] == '\0') return nullptr;
    for (int i = 0; i < settings->coop_adv_assignment_count; i++) {
        const CoopAdvAssignment *a = &settings->coop_adv_assignments[i];
        if (a->owner_uuid[0] != '\0' && strcmp(a->advancement_root_name, adv_root_name) == 0) {
            return a->owner_uuid;
        }
    }
    return nullptr;
}

void coop_set_advancement_owner(AppSettings *settings, const char *adv_root_name, const char *owner_uuid) {
    if (!settings || !adv_root_name || adv_root_name[0] == '\0') return;

    int idx = -1;
    for (int i = 0; i < settings->coop_adv_assignment_count; i++) {
        if (strcmp(settings->coop_adv_assignments[i].advancement_root_name, adv_root_name) == 0) {
            idx = i;
            break;
        }
    }

    bool clear = (owner_uuid == nullptr || owner_uuid[0] == '\0');
    if (clear) {
        if (idx >= 0) {
            // Remove by swapping the last entry into the gap.
            int last = settings->coop_adv_assignment_count - 1;
            if (idx != last) settings->coop_adv_assignments[idx] = settings->coop_adv_assignments[last];
            memset(&settings->coop_adv_assignments[last], 0, sizeof(CoopAdvAssignment));
            settings->coop_adv_assignment_count--;
        }
        return;
    }

    if (idx < 0) {
        if (settings->coop_adv_assignment_count >= MAX_COOP_ADV_ASSIGNMENTS) return;
        idx = settings->coop_adv_assignment_count++;
        memset(&settings->coop_adv_assignments[idx], 0, sizeof(CoopAdvAssignment));
        strncpy(settings->coop_adv_assignments[idx].advancement_root_name, adv_root_name,
                sizeof(settings->coop_adv_assignments[idx].advancement_root_name) - 1);
    }
    strncpy(settings->coop_adv_assignments[idx].owner_uuid, owner_uuid,
            sizeof(settings->coop_adv_assignments[idx].owner_uuid) - 1);
    settings->coop_adv_assignments[idx].owner_uuid[sizeof(settings->coop_adv_assignments[idx].owner_uuid) - 1] = '\0';
}

// Parses an already-loaded settings JSON object into `settings`, which must already
// hold defaults. `json` may be NULL, in which case every field keeps its default.
// Returns true if any field fell back to a default (signaling a re-save is needed).
static bool settings_apply_json(AppSettings *settings, cJSON *json) {
    bool defaults_were_used = false;

    // Load settings, explicitly applying defaults if a key is missing or invalid
    const cJSON *path_mode_json = cJSON_GetObjectItem(json, "path_mode");
    if (path_mode_json && cJSON_IsString(path_mode_json))
        settings->path_mode = settings_get_path_mode_from_string(
            path_mode_json->valuestring);
    else {
        settings->path_mode = PATH_MODE_INSTANCE; // Default to instance mode
        defaults_were_used = true;
    }

    const cJSON *manual_path_json = cJSON_GetObjectItem(json, "manual_saves_path");
    if (manual_path_json && cJSON_IsString(manual_path_json)) {
        strncpy(settings->manual_saves_path, manual_path_json->valuestring,
                sizeof(settings->manual_saves_path) - 1);
        settings->manual_saves_path[sizeof(settings->manual_saves_path) - 1] = '\0';
    } else {
        settings->manual_saves_path[0] = '\0';
        defaults_were_used = true;
    }

    const cJSON *fixed_world_path_json = cJSON_GetObjectItem(json, "fixed_world_path");
    if (fixed_world_path_json && cJSON_IsString(fixed_world_path_json)) {
        strncpy(settings->fixed_world_path, fixed_world_path_json->valuestring,
                sizeof(settings->fixed_world_path) - 1);
        settings->fixed_world_path[sizeof(settings->fixed_world_path) - 1] = '\0';
    } else {
        settings->fixed_world_path[0] = '\0';
        defaults_were_used = true;
    }

    const cJSON *version_json = cJSON_GetObjectItem(json, "version");
    if (version_json && cJSON_IsString(version_json)) {
        strncpy(settings->version_str, version_json->valuestring,
                sizeof(settings->version_str) - 1);
        settings->version_str[sizeof(settings->version_str) - 1] = '\0';
    } else {
        strncpy(settings->version_str, "1.16.1", sizeof(settings->version_str) - 1);
        settings->version_str[sizeof(settings->version_str) - 1] = '\0';
        defaults_were_used = true;
    }

    const cJSON *display_version_json = cJSON_GetObjectItem(json, "display_version");
    if (display_version_json && cJSON_IsString(display_version_json)) {
        strncpy(settings->display_version_str, display_version_json->valuestring,
                sizeof(settings->display_version_str) - 1);
        settings->display_version_str[sizeof(settings->display_version_str) - 1] = '\0';
    } else {
        // Default to the loaded template version if missing
        strncpy(settings->display_version_str, settings->version_str, sizeof(settings->display_version_str) - 1);
        settings->display_version_str[sizeof(settings->display_version_str) - 1] = '\0';
        defaults_were_used = true;
    }

    const cJSON *category_json = cJSON_GetObjectItem(json, "category");
    if (category_json && cJSON_IsString(category_json)) {
        strncpy(settings->category, category_json->valuestring,
                sizeof(settings->category) - 1);
        settings->category[sizeof(settings->category) - 1] = '\0';
    } else {
        strncpy(settings->category, "all_advancements", sizeof(settings->category) - 1);
        settings->category[sizeof(settings->category) - 1] = '\0';
        defaults_were_used = true;
    }

    const cJSON *optional_flag_json = cJSON_GetObjectItem(json, "optional_flag");
    if (optional_flag_json && cJSON_IsString(optional_flag_json)) {
        strncpy(settings->optional_flag, optional_flag_json->valuestring,
                sizeof(settings->optional_flag) - 1);
        settings->optional_flag[sizeof(settings->optional_flag) - 1] = '\0';
    } else {
        strncpy(settings->optional_flag, "_aatool_optimized", sizeof(settings->optional_flag) - 1);
        settings->optional_flag[sizeof(settings->optional_flag) - 1] = '\0';
        defaults_were_used = true;
    }

    const cJSON *category_display_json = cJSON_GetObjectItem(json, "category_display_name");
    if (category_display_json && cJSON_IsString(category_display_json)) {
        strncpy(settings->category_display_name, category_display_json->valuestring,
                sizeof(settings->category_display_name) - 1);
        settings->category_display_name[sizeof(settings->category_display_name) - 1] = '\0';
    } else {
        // If missing, generate it from the loaded category and flag
        generate_display_category_name(settings->category, settings->optional_flag,
                                       settings->category_display_name, sizeof(settings->category_display_name));
        defaults_were_used = true;
    }

    const cJSON *lock_display_json = cJSON_GetObjectItem(json, "lock_category_display_name");
    if (lock_display_json && cJSON_IsBool(lock_display_json)) {
        settings->lock_category_display_name = cJSON_IsTrue(lock_display_json);
    } else {
        settings->lock_category_display_name = DEFAULT_LOCK_CATEGORY_DISPLAY_NAME;
        defaults_were_used = true;
    }


    const cJSON *lang_flag_json = cJSON_GetObjectItem(json, "lang_flag");
    if (lang_flag_json && cJSON_IsString(lang_flag_json)) {
        strncpy(settings->lang_flag, lang_flag_json->valuestring, sizeof(settings->lang_flag) - 1);
        settings->lang_flag[sizeof(settings->lang_flag) - 1] = '\0';
    } else {
        settings->lang_flag[0] = '\0';
        defaults_were_used = true;
    }

    // layout_flag is optional and backwards compatible: when absent, positions fall back to
    // the default _layout file (if present) or to inline positions inside the template.
    const cJSON *layout_flag_json = cJSON_GetObjectItem(json, "layout_flag");
    if (layout_flag_json && cJSON_IsString(layout_flag_json)) {
        strncpy(settings->layout_flag, layout_flag_json->valuestring, sizeof(settings->layout_flag) - 1);
        settings->layout_flag[sizeof(settings->layout_flag) - 1] = '\0';
    } else {
        settings->layout_flag[0] = '\0';
    }

    // Load general settings, explicitly applying defaults if a key is missing or invalid
    cJSON *general_settings = cJSON_GetObjectItem(json, "general");
    if (general_settings) {
        // Load Section Order
        const cJSON *order_json = cJSON_GetObjectItem(general_settings, "section_order");
        const int saved_order_size = cJSON_IsArray(order_json) ? cJSON_GetArraySize(order_json) : 0;
        if (saved_order_size > 0 && saved_order_size <= SECTION_COUNT) {
            bool found[SECTION_COUNT] = {false};
            bool valid = true;
            for (int i = 0; i < saved_order_size; ++i) {
                cJSON *item = cJSON_GetArrayItem(order_json, i);
                if (cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint < SECTION_COUNT) {
                    int val = item->valueint;
                    if (!found[val]) {
                        settings->section_order[i] = val;
                        found[val] = true;
                    } else {
                        valid = false;
                        break;
                    }
                } else {
                    valid = false;
                    break;
                }
            }
            if (!valid) {
                // If array is malformed, revert to default
                for (int i = 0; i < SECTION_COUNT; ++i) settings->section_order[i] = TRACKER_SECTION_DEFAULT_ORDER[i];
                defaults_were_used = true;
            } else if (saved_order_size < SECTION_COUNT) {
                // Saved before newer sections existed: keep the user's order and slot each missing section in
                // right after the section it follows by default (or at the end when that one is missing too).
                int size = saved_order_size;
                for (int d = 0; d < SECTION_COUNT; ++d) {
                    int id = TRACKER_SECTION_DEFAULT_ORDER[d];
                    if (found[id]) continue;
                    int insert_at = size;
                    if (d > 0) {
                        for (int k = 0; k < size; ++k) {
                            if (settings->section_order[k] == TRACKER_SECTION_DEFAULT_ORDER[d - 1]) {
                                insert_at = k + 1;
                                break;
                            }
                        }
                    }
                    for (int k = size; k > insert_at; --k) settings->section_order[k] = settings->section_order[k - 1];
                    settings->section_order[insert_at] = id;
                    found[id] = true;
                    size++;
                }
                defaults_were_used = true;
            }
        } else {
            // If key is missing or wrong size, use default
            for (int i = 0; i < SECTION_COUNT; ++i) settings->section_order[i] = TRACKER_SECTION_DEFAULT_ORDER[i];
            defaults_were_used = true;
        }
        // Toggling the overlay window
        const cJSON *enable_overlay = cJSON_GetObjectItem(general_settings, "enable_overlay");
        if (enable_overlay && cJSON_IsBool(enable_overlay)) settings->enable_overlay = cJSON_IsTrue(enable_overlay);
        else {
            settings->enable_overlay = DEFAULT_ENABLE_OVERLAY; // Default value, is false
            defaults_were_used = true;
        }

        const cJSON *stats_per_world_legacy = cJSON_GetObjectItem(general_settings, "using_stats_per_world_legacy");
        if (stats_per_world_legacy && cJSON_IsBool(stats_per_world_legacy))
            settings->using_stats_per_world_legacy = cJSON_IsTrue(stats_per_world_legacy);
        else {
            settings->using_stats_per_world_legacy = DEFAULT_USING_STATS_PER_WORLD_LEGACY;
            defaults_were_used = true;
        }

        const cJSON *using_hermes = cJSON_GetObjectItem(general_settings, "using_hermes");
        if (using_hermes && cJSON_IsBool(using_hermes))
            settings->using_hermes = cJSON_IsTrue(using_hermes);
        else {
            settings->using_hermes = DEFAULT_USING_HERMES;
            defaults_were_used = true;
        }

        const cJSON *fps = cJSON_GetObjectItem(general_settings, "fps");
        if (fps && cJSON_IsNumber(fps) && fps->valueint != -1) settings->fps = fps->valueint;
        else {
            settings->fps = DEFAULT_FPS;
            defaults_were_used = true;
        }
        const cJSON *overlay_fps = cJSON_GetObjectItem(general_settings, "overlay_fps");
        if (overlay_fps && cJSON_IsNumber(overlay_fps) && overlay_fps->valueint != -1)
            settings->overlay_fps = (float) overlay_fps->valuedouble;
        else {
            settings->overlay_fps = DEFAULT_OVERLAY_FPS;
            defaults_were_used = true;
        }
        const cJSON *on_top = cJSON_GetObjectItem(general_settings, "always_on_top");
        if (on_top && cJSON_IsBool(on_top)) settings->tracker_always_on_top = cJSON_IsTrue(on_top);
        else {
            settings->tracker_always_on_top = DEFAULT_TRACKER_ALWAYS_ON_TOP;
            defaults_were_used = true;
        }

        const cJSON *render_mode = cJSON_GetObjectItem(general_settings, "overlay_render_mode");
        if (render_mode && cJSON_IsNumber(render_mode) && render_mode->valueint >= OVERLAY_RENDER_MODE_BELT &&
            render_mode->valueint <= OVERLAY_RENDER_MODE_COMPACT) {
            settings->overlay_render_mode = (OverlayRenderMode) render_mode->valueint;
        } else {
            settings->overlay_render_mode = DEFAULT_OVERLAY_RENDER_MODE;
            defaults_were_used = true;
        }

        const cJSON *page_interval = cJSON_GetObjectItem(general_settings, "overlay_page_interval");
        if (page_interval && cJSON_IsNumber(page_interval))
            settings->overlay_page_interval = (float) page_interval->valuedouble;
        else {
            settings->overlay_page_interval = DEFAULT_OVERLAY_PAGE_INTERVAL;
            defaults_were_used = true;
        }

        const cJSON *page_align = cJSON_GetObjectItem(general_settings, "overlay_page_align");
        if (page_align && cJSON_IsNumber(page_align) && page_align->valueint >= OVERLAY_PROGRESS_TEXT_ALIGN_LEFT &&
            page_align->valueint <= OVERLAY_PROGRESS_TEXT_ALIGN_RIGHT) {
            settings->overlay_page_align = (OverlayProgressTextAlignment) page_align->valueint;
        } else {
            settings->overlay_page_align = DEFAULT_OVERLAY_PAGE_ALIGN;
            defaults_were_used = true;
        }


        const cJSON *scroll_speed = cJSON_GetObjectItem(general_settings, "overlay_scroll_speed");
        if (scroll_speed && cJSON_IsNumber(scroll_speed)) // Scroll speed CAN be negative (right to left)
            settings->overlay_scroll_speed = (float) scroll_speed->valuedouble;
        else {
            settings->overlay_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
            defaults_were_used = true;
        }

        const cJSON *hiding_mode = cJSON_GetObjectItem(general_settings, "goal_hiding_mode");
        if (hiding_mode && cJSON_IsNumber(hiding_mode)) {
            // Guard against out-of-range values from hand-edited or newer settings files
            if (hiding_mode->valueint < HIDE_ALL_COMPLETED || hiding_mode->valueint > SHOW_ONLY_INCOMPLETE) {
                settings->goal_hiding_mode = DEFAULT_GOAL_HIDING_MODE;
                defaults_were_used = true;
            } else {
                settings->goal_hiding_mode = (GoalHidingMode) hiding_mode->valueint;
            }
        } else {
            // Backwards compatibility: Check for the old boolean key
            const cJSON *remove_completed = cJSON_GetObjectItem(general_settings, "remove_completed_goals");
            if (remove_completed && cJSON_IsBool(remove_completed)) {
                settings->goal_hiding_mode = cJSON_IsTrue(remove_completed) ? HIDE_ALL_COMPLETED : SHOW_ALL;
            } else {
                settings->goal_hiding_mode = DEFAULT_GOAL_HIDING_MODE; // Default value
            }
            defaults_were_used = true;
        }

        const cJSON *invert_hiding = cJSON_GetObjectItem(general_settings, "invert_hiding_mode");
        if (invert_hiding && cJSON_IsBool(invert_hiding)) {
            settings->invert_hiding_mode = cJSON_IsTrue(invert_hiding);
        } else {
            settings->invert_hiding_mode = DEFAULT_INVERT_HIDING_MODE;
            defaults_were_used = true;
        }

        const cJSON *print_debug = cJSON_GetObjectItem(general_settings, "print_debug_status");
        if (print_debug && cJSON_IsBool(print_debug)) settings->print_debug_status = cJSON_IsTrue(print_debug);
        else {
            settings->print_debug_status = DEFAULT_PRINT_DEBUG_STATUS;
            defaults_were_used = true;
        }

        const cJSON *align_text = cJSON_GetObjectItem(general_settings, "overlay_progress_text_align");
        if (align_text && cJSON_IsString(align_text))
            settings->overlay_progress_text_align = string_to_overlay_text_align(align_text->valuestring);
        else {
            settings->overlay_progress_text_align = DEFAULT_OVERLAY_PROGRESS_TEXT_ALIGN;
            defaults_were_used = true;
        }

        const cJSON *show_row1 = cJSON_GetObjectItem(general_settings, "overlay_show_row1");
        if (show_row1 && cJSON_IsBool(show_row1)) settings->overlay_show_row1 = cJSON_IsTrue(show_row1);
        else {
            settings->overlay_show_row1 = DEFAULT_OVERLAY_SHOW_ROW1;
            defaults_were_used = true;
        }

        const cJSON *row2_show = cJSON_GetObjectItem(general_settings, "overlay_row2_show_completed");
        if (row2_show && cJSON_IsBool(row2_show)) settings->overlay_row2_show_completed = cJSON_IsTrue(row2_show);
        else {
            settings->overlay_row2_show_completed = DEFAULT_OVERLAY_ROW2_SHOW_COMPLETED;
            defaults_were_used = true;
        }

        const cJSON *row3_show = cJSON_GetObjectItem(general_settings, "overlay_row3_show_completed");
        const cJSON *row3_hide_legacy = cJSON_GetObjectItem(general_settings, "overlay_row3_remove_completed");
        if (row3_show && cJSON_IsBool(row3_show)) settings->overlay_row3_show_completed = cJSON_IsTrue(row3_show);
        else if (row3_hide_legacy && cJSON_IsBool(row3_hide_legacy)) {
            settings->overlay_row3_show_completed = !cJSON_IsTrue(row3_hide_legacy);
            defaults_were_used = true;
        } else {
            settings->overlay_row3_show_completed = DEFAULT_OVERLAY_ROW3_SHOW_COMPLETED;
            defaults_were_used = true;
        }

        const cJSON *show_hidden = cJSON_GetObjectItem(general_settings, "overlay_show_hidden_goals");
        if (show_hidden && cJSON_IsBool(show_hidden)) settings->overlay_show_hidden_goals = cJSON_IsTrue(show_hidden);
        else {
            settings->overlay_show_hidden_goals = DEFAULT_OVERLAY_SHOW_HIDDEN_GOALS;
            defaults_were_used = true;
        }

        for (int i = 0; i < OVERLAY_HIDDEN_TYPE_COUNT; i++) {
            const cJSON *show_type = cJSON_GetObjectItem(general_settings, OVERLAY_HIDDEN_TYPE_KEYS[i]);
            if (show_type && cJSON_IsBool(show_type)) settings->overlay_show_hidden_type[i] = cJSON_IsTrue(show_type);
            else {
                settings->overlay_show_hidden_type[i] = DEFAULT_OVERLAY_SHOW_HIDDEN_TYPE;
                defaults_were_used = true;
            }
        }

        const cJSON *cycle_speed = cJSON_GetObjectItem(general_settings, "overlay_stat_cycle_speed");
        if (cycle_speed && cJSON_IsNumber(cycle_speed))
            settings->overlay_stat_cycle_speed = (float) cycle_speed->valuedouble;
        else {
            settings->overlay_stat_cycle_speed = DEFAULT_OVERLAY_STAT_CYCLE_SPEED;
            defaults_were_used = true;
        }

        const cJSON *wrap_on = cJSON_GetObjectItem(general_settings, "overlay_wrap_enabled");
        if (wrap_on && cJSON_IsBool(wrap_on))
            settings->overlay_wrap_enabled = cJSON_IsTrue(wrap_on);
        else {
            settings->overlay_wrap_enabled = DEFAULT_OVERLAY_WRAP_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *wrap_chars = cJSON_GetObjectItem(general_settings, "overlay_wrap_chars");
        if (wrap_chars && cJSON_IsNumber(wrap_chars)) {
            settings->overlay_wrap_chars = wrap_chars->valueint;
            if (settings->overlay_wrap_chars < OVERLAY_WRAP_CHARS_MIN)
                settings->overlay_wrap_chars = OVERLAY_WRAP_CHARS_MIN;
            if (settings->overlay_wrap_chars > OVERLAY_WRAP_CHARS_MAX)
                settings->overlay_wrap_chars = OVERLAY_WRAP_CHARS_MAX;
        } else {
            settings->overlay_wrap_chars = DEFAULT_OVERLAY_WRAP_CHARS;
            defaults_were_used = true;
        }

        settings->overlay_wrap_excluded_count = 0;
        const cJSON *wrap_excluded = cJSON_GetObjectItem(general_settings, "overlay_wrap_excluded");
        if (wrap_excluded && cJSON_IsArray(wrap_excluded)) {
            const cJSON *item_entry = nullptr;
            cJSON_ArrayForEach(item_entry, wrap_excluded) {
                if (settings->overlay_wrap_excluded_count >= MAX_COMPACT_CYCLE_ITEMS) break;
                const cJSON *kind = cJSON_GetObjectItem(item_entry, "kind");
                const cJSON *root = cJSON_GetObjectItem(item_entry, "root");
                if (!cJSON_IsNumber(kind) || kind->valueint < 0 || kind->valueint >= COMPACT_COUNTER_TYPE_COUNT)
                    continue;
                if (!cJSON_IsString(root) || !root->valuestring || root->valuestring[0] == '\0') continue;
                CompactCycleItem *ci = &settings->overlay_wrap_excluded[settings->overlay_wrap_excluded_count];
                ci->kind = (OverlayCompactCounterType) kind->valueint;
                strncpy(ci->root_name, root->valuestring, sizeof(ci->root_name) - 1);
                ci->root_name[sizeof(ci->root_name) - 1] = '\0';
                ci->order = 0;
                settings->overlay_wrap_excluded_count++;
            }
        }

        const cJSON *clear_anim = cJSON_GetObjectItem(general_settings, "overlay_clear_animation");
        if (clear_anim && cJSON_IsNumber(clear_anim))
            settings->overlay_clear_animation = (float) clear_anim->valuedouble;
        else {
            settings->overlay_clear_animation = DEFAULT_OVERLAY_CLEAR_ANIMATION;
            defaults_were_used = true;
        }

        const cJSON *clear_fade_on = cJSON_GetObjectItem(general_settings, "overlay_clear_fade_enabled");
        if (clear_fade_on && cJSON_IsBool(clear_fade_on))
            settings->overlay_clear_fade_enabled = cJSON_IsTrue(clear_fade_on);
        else {
            settings->overlay_clear_fade_enabled = DEFAULT_OVERLAY_CLEAR_FADE_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *clear_fade_time = cJSON_GetObjectItem(general_settings, "overlay_clear_fade_time");
        if (clear_fade_time && cJSON_IsNumber(clear_fade_time)) {
            settings->overlay_clear_fade_time = (float) clear_fade_time->valuedouble;
            if (settings->overlay_clear_fade_time < COMPACT_STACK_FADE_TIME_MIN)
                settings->overlay_clear_fade_time = COMPACT_STACK_FADE_TIME_MIN;
            if (settings->overlay_clear_fade_time > COMPACT_STACK_FADE_TIME_MAX)
                settings->overlay_clear_fade_time = COMPACT_STACK_FADE_TIME_MAX;
        } else {
            settings->overlay_clear_fade_time = DEFAULT_OVERLAY_CLEAR_FADE_TIME;
            defaults_were_used = true;
        }

        const cJSON *settle_time = cJSON_GetObjectItem(general_settings, "overlay_settle_time");
        if (settle_time && cJSON_IsNumber(settle_time)) {
            settings->overlay_settle_time = (float) settle_time->valuedouble;
            if (settings->overlay_settle_time < OVERLAY_SETTLE_TIME_MIN)
                settings->overlay_settle_time = OVERLAY_SETTLE_TIME_MIN;
            if (settings->overlay_settle_time > OVERLAY_SETTLE_TIME_MAX)
                settings->overlay_settle_time = OVERLAY_SETTLE_TIME_MAX;
        } else {
            settings->overlay_settle_time = DEFAULT_OVERLAY_SETTLE_TIME;
            defaults_were_used = true;
        }

        const cJSON *notes_font = cJSON_GetObjectItem(general_settings, "notes_use_roboto_font");
        if (notes_font && cJSON_IsBool(notes_font)) settings->notes_use_roboto_font = cJSON_IsTrue(notes_font);
        else {
            settings->notes_use_roboto_font = DEFAULT_NOTES_USE_ROBOTO;
            defaults_were_used = true;
        }

        const cJSON *per_world = cJSON_GetObjectItem(general_settings, "per_world_notes");
        if (per_world && cJSON_IsBool(per_world)) settings->per_world_notes = cJSON_IsTrue(per_world);
        else {
            settings->per_world_notes = true; // Default to true
            defaults_were_used = true;
        }

        const cJSON *check_updates = cJSON_GetObjectItem(general_settings, "check_for_updates");
        if (check_updates && cJSON_IsBool(check_updates)) settings->check_for_updates = cJSON_IsTrue(check_updates);
        else {
            settings->check_for_updates = DEFAULT_CHECK_FOR_UPDATES;
            defaults_were_used = true;
        }

        const cJSON *show_welcome = cJSON_GetObjectItem(general_settings, "show_welcome_on_startup");
        if (show_welcome && cJSON_IsBool(show_welcome)) settings->show_welcome_on_startup = cJSON_IsTrue(show_welcome);
        else {
            settings->show_welcome_on_startup = DEFAULT_SHOW_WELCOME_ON_STARTUP;
            defaults_were_used = true;
        }

        const cJSON *launch_count = cJSON_GetObjectItem(general_settings, "launch_count");
        if (launch_count && cJSON_IsNumber(launch_count)) settings->launch_count = launch_count->valueint;
        else {
            settings->launch_count = DEFAULT_LAUNCH_COUNT;
            defaults_were_used = true;
        }

        const cJSON *support_prompt_shown = cJSON_GetObjectItem(general_settings, "support_prompt_shown");
        if (support_prompt_shown && cJSON_IsBool(support_prompt_shown))
            settings->support_prompt_shown = cJSON_IsTrue(support_prompt_shown);
        else {
            settings->support_prompt_shown = DEFAULT_SUPPORT_PROMPT_SHOWN;
            defaults_were_used = true;
        }

        // --- Load Overlay Text Toggles ---
        const cJSON *show_world = cJSON_GetObjectItem(general_settings, "overlay_show_world");
        if (show_world && cJSON_IsBool(show_world)) settings->overlay_show_world = cJSON_IsTrue(show_world);
        else {
            settings->overlay_show_world = true;
            defaults_were_used = true;
        }

        const cJSON *show_run = cJSON_GetObjectItem(general_settings, "overlay_show_run_details");
        if (show_run && cJSON_IsBool(show_run)) settings->overlay_show_run_details = cJSON_IsTrue(show_run);
        else {
            settings->overlay_show_run_details = true;
            defaults_were_used = true;
        }

        const cJSON *show_prog = cJSON_GetObjectItem(general_settings, "overlay_show_progress");
        if (show_prog && cJSON_IsBool(show_prog)) settings->overlay_show_progress = cJSON_IsTrue(show_prog);
        else {
            settings->overlay_show_progress = true;
            defaults_were_used = true;
        }

        const cJSON *show_igt = cJSON_GetObjectItem(general_settings, "overlay_show_igt");
        if (show_igt && cJSON_IsBool(show_igt)) settings->overlay_show_igt = cJSON_IsTrue(show_igt);
        else {
            settings->overlay_show_igt = true;
            defaults_were_used = true;
        }

        const cJSON *igt_unit_spacing = cJSON_GetObjectItem(general_settings, "igt_unit_spacing");
        if (igt_unit_spacing && cJSON_IsBool(igt_unit_spacing))
            settings->igt_unit_spacing = cJSON_IsTrue(igt_unit_spacing);
        else {
            settings->igt_unit_spacing = false;
            defaults_were_used = true;
        }

        const cJSON *igt_always_show_ms = cJSON_GetObjectItem(general_settings, "igt_always_show_ms");
        if (igt_always_show_ms && cJSON_IsBool(igt_always_show_ms))
            settings->igt_always_show_ms = cJSON_IsTrue(igt_always_show_ms);
        else {
            settings->igt_always_show_ms = false;
            defaults_were_used = true;
        }

        const cJSON *igt_freeze_on_completion = cJSON_GetObjectItem(general_settings, "igt_freeze_on_completion");
        if (igt_freeze_on_completion && cJSON_IsBool(igt_freeze_on_completion))
            settings->igt_freeze_on_completion = cJSON_IsTrue(igt_freeze_on_completion);
        else {
            settings->igt_freeze_on_completion = DEFAULT_IGT_FREEZE_ON_COMPLETION;
            defaults_were_used = true;
        }

        const cJSON *show_update = cJSON_GetObjectItem(general_settings, "overlay_show_update_timer");
        if (show_update && cJSON_IsBool(show_update)) settings->overlay_show_update_timer = cJSON_IsTrue(show_update);
        else {
            settings->overlay_show_update_timer = false;
            defaults_were_used = true;
        }

        const cJSON *progress_sep = cJSON_GetObjectItem(general_settings, "overlay_progress_separator");
        if (progress_sep && cJSON_IsString(progress_sep) && progress_sep->valuestring[0] != '\0') {
            strncpy(settings->overlay_progress_separator, progress_sep->valuestring,
                    sizeof(settings->overlay_progress_separator) - 1);
            settings->overlay_progress_separator[sizeof(settings->overlay_progress_separator) - 1] = '\0';
        } else {
            strncpy(settings->overlay_progress_separator, "|", sizeof(settings->overlay_progress_separator) - 1);
            settings->overlay_progress_separator[sizeof(settings->overlay_progress_separator) - 1] = '\0';
            defaults_were_used = true;
        }

        const cJSON *tracker_font = cJSON_GetObjectItem(general_settings, "tracker_font_name");
        if (tracker_font && cJSON_IsString(tracker_font)) {
            strncpy(settings->tracker_font_name, tracker_font->valuestring, sizeof(settings->tracker_font_name) - 1);
            settings->tracker_font_name[sizeof(settings->tracker_font_name) - 1] = '\0';
        } else {
            strncpy(settings->tracker_font_name, DEFAULT_TRACKER_FONT, sizeof(settings->tracker_font_name) - 1);
            settings->tracker_font_name[sizeof(settings->tracker_font_name) - 1] = '\0';
            defaults_were_used = true;
        }

        const cJSON *tracker_font_size = cJSON_GetObjectItem(general_settings, "tracker_font_size");
        if (tracker_font_size && cJSON_IsNumber(tracker_font_size))
            settings->tracker_font_size = (float) tracker_font_size->valuedouble;
        else {
            settings->tracker_font_size = DEFAULT_TRACKER_FONT_SIZE;
            defaults_were_used = true;
        }

        const cJSON *tracker_sub_font_size = cJSON_GetObjectItem(general_settings, "tracker_sub_font_size");
        if (tracker_sub_font_size && cJSON_IsNumber(tracker_sub_font_size))
            settings->tracker_sub_font_size = (float) tracker_sub_font_size->valuedouble;
        else {
            settings->tracker_sub_font_size = DEFAULT_TRACKER_SUB_FONT_SIZE;
            defaults_were_used = true;
        }

        const cJSON *tracker_ui_font_size = cJSON_GetObjectItem(general_settings, "tracker_ui_font_size");
        if (tracker_ui_font_size && cJSON_IsNumber(tracker_ui_font_size))
            settings->tracker_ui_font_size = (float) tracker_ui_font_size->valuedouble;
        else {
            settings->tracker_ui_font_size = DEFAULT_TRACKER_UI_FONT_SIZE;
            defaults_were_used = true;
        }

        const cJSON *overlay_font = cJSON_GetObjectItem(general_settings, "overlay_font_name");
        if (overlay_font && cJSON_IsString(overlay_font)) {
            strncpy(settings->overlay_font_name, overlay_font->valuestring, sizeof(settings->overlay_font_name) - 1);
            settings->overlay_font_name[sizeof(settings->overlay_font_name) - 1] = '\0';
        } else {
            strncpy(settings->overlay_font_name, DEFAULT_OVERLAY_FONT, sizeof(settings->overlay_font_name) - 1);
            settings->overlay_font_name[sizeof(settings->overlay_font_name) - 1] = '\0';
            defaults_were_used = true;
        }

        const cJSON *overlay_progress_font_size = cJSON_GetObjectItem(general_settings, "overlay_progress_font_size");
        if (overlay_progress_font_size && cJSON_IsNumber(overlay_progress_font_size)) {
            settings->overlay_progress_font_size = (float) overlay_progress_font_size->valuedouble;
        } else {
            settings->overlay_progress_font_size = DEFAULT_OVERLAY_FONT_SIZE;
            defaults_were_used = true;
        }
        if (settings->overlay_progress_font_size < OVERLAY_FONT_SIZE_MIN)
            settings->overlay_progress_font_size = OVERLAY_FONT_SIZE_MIN;
        if (settings->overlay_progress_font_size > OVERLAY_FONT_SIZE_MAX)
            settings->overlay_progress_font_size = OVERLAY_FONT_SIZE_MAX;

        const cJSON *overlay_row_font_size = cJSON_GetObjectItem(general_settings, "overlay_row_font_size");
        if (overlay_row_font_size && cJSON_IsNumber(overlay_row_font_size)) {
            settings->overlay_row_font_size = (float) overlay_row_font_size->valuedouble;
        } else {
            settings->overlay_row_font_size = DEFAULT_OVERLAY_ROW_FONT_SIZE;
            defaults_were_used = true;
        }
        if (settings->overlay_row_font_size < OVERLAY_FONT_SIZE_MIN)
            settings->overlay_row_font_size = OVERLAY_FONT_SIZE_MIN;
        if (settings->overlay_row_font_size > OVERLAY_FONT_SIZE_MAX)
            settings->overlay_row_font_size = OVERLAY_FONT_SIZE_MAX;

        const cJSON *ui_font = cJSON_GetObjectItem(general_settings, "ui_font_name");
        if (ui_font && cJSON_IsString(ui_font)) {
            strncpy(settings->ui_font_name, ui_font->valuestring, sizeof(settings->ui_font_name) - 1);
            settings->ui_font_name[sizeof(settings->ui_font_name) - 1] = '\0';
        } else {
            strncpy(settings->ui_font_name, DEFAULT_UI_FONT, sizeof(settings->ui_font_name) - 1);
            settings->ui_font_name[sizeof(settings->ui_font_name) - 1] = '\0';
            defaults_were_used = true;
        }

        const cJSON *ui_font_size = cJSON_GetObjectItem(general_settings, "ui_font_size");
        if (ui_font_size && cJSON_IsNumber(ui_font_size)) settings->ui_font_size = (float) ui_font_size->valuedouble;
        else {
            settings->ui_font_size = DEFAULT_UI_FONT_SIZE;
            defaults_were_used = true;
        }
    } else {
        defaults_were_used = true;
    }

    cJSON *visual_settings = cJSON_GetObjectItem(json, "visuals");
    if (visual_settings) {
        WindowRect default_window = {DEFAULT_WINDOW_POS, DEFAULT_WINDOW_POS, DEFAULT_WINDOW_SIZE, DEFAULT_WINDOW_SIZE};
        if (load_window_rect(visual_settings, "tracker_window", &settings->tracker_window, &default_window))
            defaults_were_used = true;
        if (load_window_rect(visual_settings, "overlay_window", &settings->overlay_window, &default_window))
            defaults_were_used = true;
        const cJSON *tracker_fullscreen_json = cJSON_GetObjectItem(visual_settings, "tracker_fullscreen");
        if (cJSON_IsBool(tracker_fullscreen_json)) {
            settings->tracker_fullscreen = cJSON_IsTrue(tracker_fullscreen_json);
        } else {
            settings->tracker_fullscreen = false;
            defaults_were_used = true;
        }
        if (load_color(visual_settings, "tracker_bg_color", &settings->tracker_bg_color, &DEFAULT_TRACKER_BG_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "overlay_bg_color", &settings->overlay_bg_color, &DEFAULT_OVERLAY_BG_COLOR))
            defaults_were_used = true;

        const cJSON *overlay_transparent_json = cJSON_GetObjectItem(visual_settings, "overlay_transparent");
        if (overlay_transparent_json && cJSON_IsBool(overlay_transparent_json)) {
            settings->overlay_transparent = cJSON_IsTrue(overlay_transparent_json);
        } else {
            settings->overlay_transparent = DEFAULT_OVERLAY_TRANSPARENT;
            defaults_were_used = true;
        }

        if (load_color(visual_settings, "text_color", &settings->text_color, &DEFAULT_TEXT_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "overlay_text_color", &settings->overlay_text_color,
                       &DEFAULT_OVERLAY_TEXT_COLOR))
            defaults_were_used = true;

        const cJSON *vertical_spacing_json = cJSON_GetObjectItem(visual_settings, "tracker_vertical_spacing");
        if (vertical_spacing_json && cJSON_IsNumber(vertical_spacing_json)) {
            settings->tracker_vertical_spacing = (float) vertical_spacing_json->valuedouble;
        } else {
            settings->tracker_vertical_spacing = DEFAULT_TRACKER_VERTICAL_SPACING;
            defaults_were_used = true;
        }

        const cJSON *criteria_vertical_spacing_json = cJSON_GetObjectItem(
            visual_settings, "tracker_criteria_vertical_spacing");
        if (criteria_vertical_spacing_json && cJSON_IsNumber(criteria_vertical_spacing_json)) {
            settings->tracker_criteria_vertical_spacing = (float) criteria_vertical_spacing_json->valuedouble;
            if (settings->tracker_criteria_vertical_spacing < 0.0f)
                settings->tracker_criteria_vertical_spacing = 0.0f;
        } else {
            settings->tracker_criteria_vertical_spacing = DEFAULT_TRACKER_CRITERIA_VERTICAL_SPACING;
            defaults_were_used = true;
        }

        // --- Load Background Paths ---
        const cJSON *bg_path_json = cJSON_GetObjectItem(visual_settings, "adv_bg_path");
        if (bg_path_json && cJSON_IsString(bg_path_json)) {
            strncpy(settings->adv_bg_path, bg_path_json->valuestring, sizeof(settings->adv_bg_path) - 1);
            settings->adv_bg_path[sizeof(settings->adv_bg_path) - 1] = '\0';
        } else {
            strncpy(settings->adv_bg_path, DEFAULT_ADV_BG_PATH, sizeof(settings->adv_bg_path) - 1);
            settings->adv_bg_path[sizeof(settings->adv_bg_path) - 1] = '\0';
            defaults_were_used = true;
        }

        const cJSON *bg_half_path_json = cJSON_GetObjectItem(visual_settings, "adv_bg_half_done_path");
        if (bg_half_path_json && cJSON_IsString(bg_half_path_json)) {
            strncpy(settings->adv_bg_half_done_path, bg_half_path_json->valuestring,
                    sizeof(settings->adv_bg_half_done_path) - 1);
            settings->adv_bg_half_done_path[sizeof(settings->adv_bg_half_done_path) - 1] = '\0';
        } else {
            strncpy(settings->adv_bg_half_done_path, DEFAULT_ADV_BG_HALF_DONE_PATH,
                    sizeof(settings->adv_bg_half_done_path) - 1);
            settings->adv_bg_half_done_path[sizeof(settings->adv_bg_half_done_path) - 1] = '\0';
            defaults_were_used = true;
        }

        const cJSON *bg_done_path_json = cJSON_GetObjectItem(visual_settings, "adv_bg_done_path");
        if (bg_done_path_json && cJSON_IsString(bg_done_path_json)) {
            strncpy(settings->adv_bg_done_path, bg_done_path_json->valuestring, sizeof(settings->adv_bg_done_path) - 1);
            settings->adv_bg_done_path[sizeof(settings->adv_bg_done_path) - 1] = '\0';
        } else {
            strncpy(settings->adv_bg_done_path, DEFAULT_ADV_BG_DONE_PATH, sizeof(settings->adv_bg_done_path) - 1);
            settings->adv_bg_done_path[sizeof(settings->adv_bg_done_path) - 1] = '\0';
            defaults_were_used = true;
        }

        // --- Overlay background textures ---
        const cJSON *overlay_custom_bg = cJSON_GetObjectItem(visual_settings, "overlay_custom_bg_enabled");
        if (overlay_custom_bg && cJSON_IsBool(overlay_custom_bg)) {
            settings->overlay_custom_bg_enabled = cJSON_IsTrue(overlay_custom_bg);
        } else {
            settings->overlay_custom_bg_enabled = DEFAULT_OVERLAY_CUSTOM_BG_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *overlay_bg_alternate = cJSON_GetObjectItem(visual_settings, "overlay_bg_alternate_enabled");
        if (overlay_bg_alternate && cJSON_IsBool(overlay_bg_alternate)) {
            settings->overlay_bg_alternate_enabled = cJSON_IsTrue(overlay_bg_alternate);
        } else {
            settings->overlay_bg_alternate_enabled = DEFAULT_OVERLAY_BG_ALTERNATE_ENABLED;
            defaults_were_used = true;
        }

        const struct {
            const char *key;
            char *path; // MAX_PATH_LENGTH
            const char *default_path;
        } overlay_bg_paths[] = {
            {"overlay_adv_bg_path", settings->overlay_adv_bg_path, DEFAULT_ADV_BG_PATH},
            {"overlay_adv_bg_half_done_path", settings->overlay_adv_bg_half_done_path, DEFAULT_ADV_BG_HALF_DONE_PATH},
            {"overlay_adv_bg_done_path", settings->overlay_adv_bg_done_path, DEFAULT_ADV_BG_DONE_PATH},
            {"overlay_adv_bg_alternate_path", settings->overlay_adv_bg_alternate_path,
             DEFAULT_OVERLAY_ADV_BG_ALTERNATE_PATH},
            {"overlay_adv_bg_alternate_half_done_path", settings->overlay_adv_bg_alternate_half_done_path,
             DEFAULT_OVERLAY_ADV_BG_ALTERNATE_HALF_DONE_PATH},
            {"overlay_adv_bg_alternate_done_path", settings->overlay_adv_bg_alternate_done_path,
             DEFAULT_OVERLAY_ADV_BG_ALTERNATE_DONE_PATH},
        };
        for (const auto &bg: overlay_bg_paths) {
            const cJSON *bg_json = cJSON_GetObjectItem(visual_settings, bg.key);
            bool bg_valid = bg_json && cJSON_IsString(bg_json);
            if (!bg_valid) defaults_were_used = true;
            strncpy(bg.path, bg_valid ? bg_json->valuestring : bg.default_path, MAX_PATH_LENGTH - 1);
            bg.path[MAX_PATH_LENGTH - 1] = '\0';
        }

        // --- Icon size and position within the background texture ---
        const cJSON *icon_size_json = cJSON_GetObjectItem(visual_settings, "adv_icon_size");
        if (icon_size_json && cJSON_IsNumber(icon_size_json))
            settings->adv_icon_size = (float) icon_size_json->valuedouble;
        else {
            settings->adv_icon_size = DEFAULT_ADV_ICON_SIZE;
            defaults_were_used = true;
        }

        const cJSON *icon_off_x_json = cJSON_GetObjectItem(visual_settings, "adv_icon_offset_x");
        if (icon_off_x_json && cJSON_IsNumber(icon_off_x_json))
            settings->adv_icon_offset_x = (float) icon_off_x_json->valuedouble;
        else {
            settings->adv_icon_offset_x = DEFAULT_ADV_ICON_OFFSET_X;
            defaults_were_used = true;
        }

        const cJSON *icon_off_y_json = cJSON_GetObjectItem(visual_settings, "adv_icon_offset_y");
        if (icon_off_y_json && cJSON_IsNumber(icon_off_y_json))
            settings->adv_icon_offset_y = (float) icon_off_y_json->valuedouble;
        else {
            settings->adv_icon_offset_y = DEFAULT_ADV_ICON_OFFSET_Y;
            defaults_were_used = true;
        }

        const cJSON *tracker_shared_json = cJSON_GetObjectItem(visual_settings, "tracker_shared_icon_size");
        if (tracker_shared_json && cJSON_IsNumber(tracker_shared_json))
            settings->tracker_shared_icon_size = (float) tracker_shared_json->valuedouble;
        else {
            settings->tracker_shared_icon_size = DEFAULT_TRACKER_SHARED_ICON_SIZE;
            defaults_were_used = true;
        }
        if (settings->tracker_shared_icon_size < TRACKER_SHARED_ICON_SIZE_MIN)
            settings->tracker_shared_icon_size = TRACKER_SHARED_ICON_SIZE_MIN;
        if (settings->tracker_shared_icon_size > TRACKER_SUB_ICON_BOX_SIZE)
            settings->tracker_shared_icon_size = TRACKER_SUB_ICON_BOX_SIZE;

        const cJSON *tracker_shared_keep_json = cJSON_GetObjectItem(visual_settings,
                                                                    "tracker_shared_icon_keep_redundant");
        if (tracker_shared_keep_json && cJSON_IsBool(tracker_shared_keep_json))
            settings->tracker_shared_icon_keep_redundant = cJSON_IsTrue(tracker_shared_keep_json);
        else {
            settings->tracker_shared_icon_keep_redundant = DEFAULT_TRACKER_SHARED_ICON_KEEP_REDUNDANT;
            defaults_were_used = true;
        }

        // Clamp to valid bounds so the icon box always stays inside the 96x96 background.
        if (settings->adv_icon_size < ADV_ICON_MIN_SIZE) settings->adv_icon_size = ADV_ICON_MIN_SIZE;
        if (settings->adv_icon_size > ADV_ICON_BG_SIZE) settings->adv_icon_size = ADV_ICON_BG_SIZE;
        const float icon_max_off = ADV_ICON_BG_SIZE - settings->adv_icon_size;
        if (settings->adv_icon_offset_x < 0.0f) settings->adv_icon_offset_x = 0.0f;
        if (settings->adv_icon_offset_x > icon_max_off) settings->adv_icon_offset_x = icon_max_off;
        if (settings->adv_icon_offset_y < 0.0f) settings->adv_icon_offset_y = 0.0f;
        if (settings->adv_icon_offset_y > icon_max_off) settings->adv_icon_offset_y = icon_max_off;

        // --- Compact mode panel ---
        const cJSON *compact_path_json = cJSON_GetObjectItem(visual_settings, "compact_panel_path");
        if (compact_path_json && cJSON_IsString(compact_path_json)) {
            strncpy(settings->compact_panel_path, compact_path_json->valuestring,
                    sizeof(settings->compact_panel_path) - 1);
            settings->compact_panel_path[sizeof(settings->compact_panel_path) - 1] = '\0';
        } else {
            strncpy(settings->compact_panel_path, DEFAULT_COMPACT_PANEL_PATH, sizeof(settings->compact_panel_path) - 1);
            settings->compact_panel_path[sizeof(settings->compact_panel_path) - 1] = '\0';
            defaults_were_used = true;
        }

        const cJSON *compact_il = cJSON_GetObjectItem(visual_settings, "compact_panel_inset_left");
        if (compact_il && cJSON_IsNumber(compact_il)) settings->compact_panel_inset_left = compact_il->valueint;
        else {
            settings->compact_panel_inset_left = DEFAULT_COMPACT_PANEL_INSET;
            defaults_were_used = true;
        }

        const cJSON *compact_ir = cJSON_GetObjectItem(visual_settings, "compact_panel_inset_right");
        if (compact_ir && cJSON_IsNumber(compact_ir)) settings->compact_panel_inset_right = compact_ir->valueint;
        else {
            settings->compact_panel_inset_right = DEFAULT_COMPACT_PANEL_INSET;
            defaults_were_used = true;
        }

        const cJSON *compact_it = cJSON_GetObjectItem(visual_settings, "compact_panel_inset_top");
        if (compact_it && cJSON_IsNumber(compact_it)) settings->compact_panel_inset_top = compact_it->valueint;
        else {
            settings->compact_panel_inset_top = DEFAULT_COMPACT_PANEL_INSET;
            defaults_were_used = true;
        }

        const cJSON *compact_ib = cJSON_GetObjectItem(visual_settings, "compact_panel_inset_bottom");
        if (compact_ib && cJSON_IsNumber(compact_ib)) settings->compact_panel_inset_bottom = compact_ib->valueint;
        else {
            settings->compact_panel_inset_bottom = DEFAULT_COMPACT_PANEL_INSET;
            defaults_were_used = true;
        }

        const cJSON *compact_scale = cJSON_GetObjectItem(visual_settings, "compact_panel_pixel_scale");
        if (compact_scale && cJSON_IsNumber(compact_scale))
            settings->compact_panel_pixel_scale = compact_scale->valueint;
        else {
            settings->compact_panel_pixel_scale = DEFAULT_COMPACT_PANEL_PIXEL_SCALE;
            defaults_were_used = true;
        }

        const cJSON *compact_pad = cJSON_GetObjectItem(visual_settings, "compact_panel_padding");
        if (compact_pad && cJSON_IsNumber(compact_pad))
            settings->compact_panel_padding = (float) compact_pad->valuedouble;
        else {
            settings->compact_panel_padding = DEFAULT_COMPACT_PANEL_PADDING;
            defaults_were_used = true;
        }

        const cJSON *compact_align = cJSON_GetObjectItem(visual_settings, "compact_panel_align");
        if (compact_align && cJSON_IsNumber(compact_align) && compact_align->valueint >=
            OVERLAY_PROGRESS_TEXT_ALIGN_LEFT
            && compact_align->valueint <= OVERLAY_PROGRESS_TEXT_ALIGN_RIGHT) {
            settings->compact_panel_align = (OverlayProgressTextAlignment) compact_align->valueint;
        } else {
            settings->compact_panel_align = DEFAULT_COMPACT_PANEL_ALIGN;
            defaults_were_used = true;
        }

        const cJSON *compact_text_align = cJSON_GetObjectItem(visual_settings, "compact_panel_text_align");
        if (compact_text_align && cJSON_IsNumber(compact_text_align) && compact_text_align->valueint >=
            OVERLAY_PROGRESS_TEXT_ALIGN_LEFT
            && compact_text_align->valueint <= OVERLAY_PROGRESS_TEXT_ALIGN_RIGHT) {
            settings->compact_panel_text_align = (OverlayProgressTextAlignment) compact_text_align->valueint;
        } else {
            settings->compact_panel_text_align = DEFAULT_COMPACT_PANEL_TEXT_ALIGN;
            defaults_were_used = true;
        }

        const cJSON *compact_goal_icon = cJSON_GetObjectItem(visual_settings, "compact_panel_goal_icon");
        if (compact_goal_icon && cJSON_IsBool(compact_goal_icon)) {
            settings->compact_panel_goal_icon = cJSON_IsTrue(compact_goal_icon);
        } else {
            settings->compact_panel_goal_icon = DEFAULT_COMPACT_PANEL_GOAL_ICON;
            defaults_were_used = true;
        }

        const cJSON *compact_overlay_names = cJSON_GetObjectItem(visual_settings, "compact_use_overlay_names");
        if (compact_overlay_names && cJSON_IsBool(compact_overlay_names)) {
            settings->compact_use_overlay_names = cJSON_IsTrue(compact_overlay_names);
        } else {
            settings->compact_use_overlay_names = DEFAULT_COMPACT_USE_OVERLAY_NAMES;
            defaults_were_used = true;
        }

        const cJSON *compact_label_font = cJSON_GetObjectItem(visual_settings, "compact_label_font_name");
        if (compact_label_font && cJSON_IsString(compact_label_font)) {
            strncpy(settings->compact_label_font_name, compact_label_font->valuestring,
                    sizeof(settings->compact_label_font_name) - 1);
            settings->compact_label_font_name[sizeof(settings->compact_label_font_name) - 1] = '\0';
        } else {
            strncpy(settings->compact_label_font_name, DEFAULT_COMPACT_LABEL_FONT,
                    sizeof(settings->compact_label_font_name) - 1);
            settings->compact_label_font_name[sizeof(settings->compact_label_font_name) - 1] = '\0';
            defaults_were_used = true;
        }

        const cJSON *compact_count_font = cJSON_GetObjectItem(visual_settings, "compact_count_font_name");
        if (compact_count_font && cJSON_IsString(compact_count_font)) {
            strncpy(settings->compact_count_font_name, compact_count_font->valuestring,
                    sizeof(settings->compact_count_font_name) - 1);
            settings->compact_count_font_name[sizeof(settings->compact_count_font_name) - 1] = '\0';
        } else {
            strncpy(settings->compact_count_font_name, DEFAULT_COMPACT_COUNT_FONT,
                    sizeof(settings->compact_count_font_name) - 1);
            settings->compact_count_font_name[sizeof(settings->compact_count_font_name) - 1] = '\0';
            defaults_were_used = true;
        }

        const cJSON *compact_stack_font = cJSON_GetObjectItem(visual_settings, "compact_stack_font_name");
        if (compact_stack_font && cJSON_IsString(compact_stack_font)) {
            strncpy(settings->compact_stack_font_name, compact_stack_font->valuestring,
                    sizeof(settings->compact_stack_font_name) - 1);
            settings->compact_stack_font_name[sizeof(settings->compact_stack_font_name) - 1] = '\0';
        } else {
            strncpy(settings->compact_stack_font_name, DEFAULT_COMPACT_STACK_FONT,
                    sizeof(settings->compact_stack_font_name) - 1);
            settings->compact_stack_font_name[sizeof(settings->compact_stack_font_name) - 1] = '\0';
            defaults_were_used = true;
        }

        const cJSON *compact_label_size = cJSON_GetObjectItem(visual_settings, "compact_label_font_size");
        if (compact_label_size && cJSON_IsNumber(compact_label_size))
            settings->compact_label_font_size = (float) compact_label_size->valuedouble;
        else {
            settings->compact_label_font_size = DEFAULT_COMPACT_LABEL_FONT_SIZE;
            defaults_were_used = true;
        }

        const cJSON *compact_count_size = cJSON_GetObjectItem(visual_settings, "compact_count_font_size");
        if (compact_count_size && cJSON_IsNumber(compact_count_size))
            settings->compact_count_font_size = (float) compact_count_size->valuedouble;
        else {
            settings->compact_count_font_size = DEFAULT_COMPACT_COUNT_FONT_SIZE;
            defaults_were_used = true;
        }

        const cJSON *compact_stack_size = cJSON_GetObjectItem(visual_settings, "compact_stack_font_size");
        if (compact_stack_size && cJSON_IsNumber(compact_stack_size))
            settings->compact_stack_font_size = (float) compact_stack_size->valuedouble;
        else {
            settings->compact_stack_font_size = DEFAULT_COMPACT_STACK_FONT_SIZE;
            defaults_were_used = true;
        }

        const cJSON *compact_panel_line_gap = cJSON_GetObjectItem(visual_settings, "compact_panel_line_gap");
        if (compact_panel_line_gap && cJSON_IsNumber(compact_panel_line_gap))
            settings->compact_panel_line_gap = (float) compact_panel_line_gap->valuedouble;
        else {
            settings->compact_panel_line_gap = DEFAULT_COMPACT_PANEL_LINE_GAP;
            defaults_were_used = true;
        }

        const cJSON *compact_types = cJSON_GetObjectItem(visual_settings, "compact_cycle_types");
        // Selection order, one entry per compact_cycle_types entry and in the same positions. A
        // settings.json written before the panel followed selection order has none, and the
        // normalize call at the end of the load numbers everything in the legacy display order.
        const cJSON *compact_type_orders = cJSON_GetObjectItem(visual_settings, "compact_cycle_type_orders");
        bool have_type_orders = compact_type_orders && cJSON_IsArray(compact_type_orders);
        for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) {
            settings->compact_cycle_type[i] = false;
            settings->compact_cycle_type_order[i] = 0;
        }
        if (compact_types && cJSON_IsArray(compact_types)) {
            int type_pos = 0;
            const cJSON *type_entry = nullptr;
            cJSON_ArrayForEach(type_entry, compact_types) {
                if (cJSON_IsNumber(type_entry) && type_entry->valueint >= 0
                    && type_entry->valueint < COMPACT_COUNTER_TYPE_COUNT) {
                    settings->compact_cycle_type[type_entry->valueint] = true;
                    const cJSON *type_order = have_type_orders
                                                  ? cJSON_GetArrayItem(compact_type_orders, type_pos)
                                                  : nullptr;
                    if (type_order && cJSON_IsNumber(type_order) && type_order->valueint > 0)
                        settings->compact_cycle_type_order[type_entry->valueint] = type_order->valueint;
                }
                type_pos++;
            }
        } else {
            settings->compact_cycle_type[COMPACT_COUNTER_ADVANCEMENTS] = true;
            defaults_were_used = true;
        }

        settings->compact_cycle_item_count = 0;
        const cJSON *compact_items = cJSON_GetObjectItem(visual_settings, "compact_cycle_items");
        if (compact_items && cJSON_IsArray(compact_items)) {
            const cJSON *item_entry = nullptr;
            cJSON_ArrayForEach(item_entry, compact_items) {
                if (settings->compact_cycle_item_count >= MAX_COMPACT_CYCLE_ITEMS) break;
                const cJSON *kind = cJSON_GetObjectItem(item_entry, "kind");
                const cJSON *root = cJSON_GetObjectItem(item_entry, "root");
                if (!cJSON_IsNumber(kind) || kind->valueint < 0 || kind->valueint >= COMPACT_COUNTER_TYPE_COUNT)
                    continue;
                if (!cJSON_IsString(root) || !root->valuestring || root->valuestring[0] == '\0') continue;
                CompactCycleItem *ci = &settings->compact_cycle_items[settings->compact_cycle_item_count];
                ci->kind = (OverlayCompactCounterType) kind->valueint;
                strncpy(ci->root_name, root->valuestring, sizeof(ci->root_name) - 1);
                ci->root_name[sizeof(ci->root_name) - 1] = '\0';
                const cJSON *item_order = cJSON_GetObjectItem(item_entry, "order");
                ci->order = (cJSON_IsNumber(item_order) && item_order->valueint > 0) ? item_order->valueint : 0;
                settings->compact_cycle_item_count++;
            }
        }

        const cJSON *compact_cycle = cJSON_GetObjectItem(visual_settings, "compact_cycle_interval");
        if (compact_cycle && cJSON_IsNumber(compact_cycle)) {
            settings->compact_cycle_interval = (float) compact_cycle->valuedouble;
            if (settings->compact_cycle_interval < COMPACT_CYCLE_INTERVAL_MIN)
                settings->compact_cycle_interval = COMPACT_CYCLE_INTERVAL_MIN;
            if (settings->compact_cycle_interval > COMPACT_CYCLE_INTERVAL_MAX)
                settings->compact_cycle_interval = COMPACT_CYCLE_INTERVAL_MAX;
        } else {
            settings->compact_cycle_interval = DEFAULT_COMPACT_CYCLE_INTERVAL;
            defaults_were_used = true;
        }

        const cJSON *compact_run_counter = cJSON_GetObjectItem(visual_settings, "compact_cycle_run_counter");
        if (compact_run_counter && cJSON_IsBool(compact_run_counter)) {
            settings->compact_cycle_run_counter = cJSON_IsTrue(compact_run_counter);
        } else {
            settings->compact_cycle_run_counter = DEFAULT_COMPACT_CYCLE_RUN_COUNTER;
            defaults_were_used = true;
        }
        const cJSON *compact_run_percent = cJSON_GetObjectItem(visual_settings, "compact_cycle_run_percent");
        if (compact_run_percent && cJSON_IsBool(compact_run_percent)) {
            settings->compact_cycle_run_percent = cJSON_IsTrue(compact_run_percent);
        } else {
            settings->compact_cycle_run_percent = DEFAULT_COMPACT_CYCLE_RUN_PERCENT;
            defaults_were_used = true;
        }
        const cJSON *rc_order = cJSON_GetObjectItem(visual_settings, "compact_cycle_run_counter_order");
        settings->compact_cycle_run_counter_order =
                (cJSON_IsNumber(rc_order) && rc_order->valueint > 0) ? rc_order->valueint : 0;
        const cJSON *rp_order = cJSON_GetObjectItem(visual_settings, "compact_cycle_run_percent_order");
        settings->compact_cycle_run_percent_order =
                (cJSON_IsNumber(rp_order) && rp_order->valueint > 0) ? rp_order->valueint : 0;
        // The whole cycle selection is loaded by now, so give anything that came in without an
        // order its legacy place and leave the numbering gap-free.
        settings_compact_cycle_order_normalize(settings);
        const cJSON *compact_chain = cJSON_GetObjectItem(visual_settings, "compact_chain_entries");
        if (compact_chain && cJSON_IsBool(compact_chain)) {
            settings->compact_chain_entries = cJSON_IsTrue(compact_chain);
        } else {
            settings->compact_chain_entries = DEFAULT_COMPACT_CHAIN_ENTRIES;
            defaults_were_used = true;
        }
        const cJSON *compact_chain_sep = cJSON_GetObjectItem(visual_settings, "compact_chain_separator");
        if (compact_chain_sep && cJSON_IsString(compact_chain_sep) && compact_chain_sep->valuestring[0] != '\0') {
            strncpy(settings->compact_chain_separator, compact_chain_sep->valuestring,
                    sizeof(settings->compact_chain_separator) - 1);
            settings->compact_chain_separator[sizeof(settings->compact_chain_separator) - 1] = '\0';
        } else {
            strncpy(settings->compact_chain_separator, DEFAULT_COMPACT_CHAIN_SEPARATOR,
                    sizeof(settings->compact_chain_separator) - 1);
            settings->compact_chain_separator[sizeof(settings->compact_chain_separator) - 1] = '\0';
            defaults_were_used = true;
        }
        const cJSON *compact_customized = cJSON_GetObjectItem(visual_settings, "compact_cycle_customized");
        if (compact_customized && cJSON_IsBool(compact_customized)) {
            settings->compact_cycle_customized = cJSON_IsTrue(compact_customized);
        } else {
            settings->compact_cycle_customized = DEFAULT_COMPACT_CYCLE_CUSTOMIZED;
            defaults_were_used = true;
        }

        // Row-1 icon strip above the panel.
        const cJSON *compact_show_icons = cJSON_GetObjectItem(visual_settings, "compact_show_row1_icons");
        if (compact_show_icons && cJSON_IsBool(compact_show_icons))
            settings->compact_show_row1_icons = cJSON_IsTrue(compact_show_icons);
        else {
            settings->compact_show_row1_icons = DEFAULT_COMPACT_SHOW_ROW1_ICONS;
            defaults_were_used = true;
        }

        const cJSON *compact_icon_cycle = cJSON_GetObjectItem(visual_settings, "compact_icon_cycle_interval");
        if (compact_icon_cycle && cJSON_IsNumber(compact_icon_cycle)) {
            settings->compact_icon_cycle_interval = (float) compact_icon_cycle->valuedouble;
            if (settings->compact_icon_cycle_interval < COMPACT_ICON_CYCLE_INTERVAL_MIN)
                settings->compact_icon_cycle_interval = COMPACT_ICON_CYCLE_INTERVAL_MIN;
            if (settings->compact_icon_cycle_interval > COMPACT_ICON_CYCLE_INTERVAL_MAX)
                settings->compact_icon_cycle_interval = COMPACT_ICON_CYCLE_INTERVAL_MAX;
        } else {
            settings->compact_icon_cycle_interval = DEFAULT_COMPACT_ICON_CYCLE_INTERVAL;
            defaults_were_used = true;
        }

        const cJSON *compact_icon_gap = cJSON_GetObjectItem(visual_settings, "compact_icon_row_gap");
        if (compact_icon_gap && cJSON_IsNumber(compact_icon_gap)) {
            settings->compact_icon_row_gap = (float) compact_icon_gap->valuedouble;
            if (settings->compact_icon_row_gap < COMPACT_ICON_ROW_GAP_MIN)
                settings->compact_icon_row_gap = COMPACT_ICON_ROW_GAP_MIN;
            if (settings->compact_icon_row_gap > COMPACT_ICON_ROW_GAP_MAX)
                settings->compact_icon_row_gap = COMPACT_ICON_ROW_GAP_MAX;
        } else {
            settings->compact_icon_row_gap = DEFAULT_COMPACT_ICON_ROW_GAP;
            defaults_were_used = true;
        }

        const cJSON *compact_row1_spacing_json = cJSON_GetObjectItem(visual_settings, "compact_row1_spacing");
        if (compact_row1_spacing_json && cJSON_IsNumber(compact_row1_spacing_json)) {
            settings->compact_row1_spacing = (float) compact_row1_spacing_json->valuedouble;
            if (settings->compact_row1_spacing < 0.0f) settings->compact_row1_spacing = 0.0f;
            if (settings->compact_row1_spacing > 7680.0f) settings->compact_row1_spacing = 7680.0f;
        } else {
            settings->compact_row1_spacing = DEFAULT_COMPACT_ROW1_SPACING;
            defaults_were_used = true;
        }

        const cJSON *compact_row1_clear_json = cJSON_GetObjectItem(visual_settings, "compact_row1_clear_animation");
        if (compact_row1_clear_json && cJSON_IsNumber(compact_row1_clear_json)) {
            settings->compact_row1_clear_animation = (float) compact_row1_clear_json->valuedouble;
            if (settings->compact_row1_clear_animation < -10.0f) settings->compact_row1_clear_animation = -10.0f;
            if (settings->compact_row1_clear_animation > 10.0f) settings->compact_row1_clear_animation = 10.0f;
        } else {
            settings->compact_row1_clear_animation = DEFAULT_COMPACT_ROW1_CLEAR_ANIMATION;
            defaults_were_used = true;
        }

        const cJSON *compact_row1_fade_on = cJSON_GetObjectItem(visual_settings, "compact_row1_fade_enabled");
        if (compact_row1_fade_on && cJSON_IsBool(compact_row1_fade_on))
            settings->compact_row1_fade_enabled = cJSON_IsTrue(compact_row1_fade_on);
        else {
            settings->compact_row1_fade_enabled = DEFAULT_COMPACT_ROW1_FADE_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *compact_row1_fade_json = cJSON_GetObjectItem(visual_settings, "compact_row1_fade_time");
        if (compact_row1_fade_json && cJSON_IsNumber(compact_row1_fade_json)) {
            settings->compact_row1_fade_time = (float) compact_row1_fade_json->valuedouble;
            if (settings->compact_row1_fade_time < COMPACT_STACK_FADE_TIME_MIN)
                settings->compact_row1_fade_time = COMPACT_STACK_FADE_TIME_MIN;
            if (settings->compact_row1_fade_time > COMPACT_STACK_FADE_TIME_MAX)
                settings->compact_row1_fade_time = COMPACT_STACK_FADE_TIME_MAX;
        } else {
            settings->compact_row1_fade_time = DEFAULT_COMPACT_ROW1_FADE_TIME;
            defaults_were_used = true;
        }

        const cJSON *compact_row1_settle_json = cJSON_GetObjectItem(visual_settings, "compact_row1_settle_time");
        if (compact_row1_settle_json && cJSON_IsNumber(compact_row1_settle_json)) {
            settings->compact_row1_settle_time = (float) compact_row1_settle_json->valuedouble;
            if (settings->compact_row1_settle_time < OVERLAY_SETTLE_TIME_MIN)
                settings->compact_row1_settle_time = OVERLAY_SETTLE_TIME_MIN;
            if (settings->compact_row1_settle_time > OVERLAY_SETTLE_TIME_MAX)
                settings->compact_row1_settle_time = OVERLAY_SETTLE_TIME_MAX;
        } else {
            settings->compact_row1_settle_time = DEFAULT_COMPACT_ROW1_SETTLE_TIME;
            defaults_were_used = true;
        }

        // Shared-parent overlay size on a strip icon. The upper cap against compact_row1_icon_size is
        // applied later, once that value has been read (it loads after this compact block).
        const cJSON *compact_icon_shared = cJSON_GetObjectItem(visual_settings, "compact_icon_shared_size");
        if (compact_icon_shared && cJSON_IsNumber(compact_icon_shared)) {
            settings->compact_icon_shared_size = (float) compact_icon_shared->valuedouble;
            if (settings->compact_icon_shared_size < COMPACT_ICON_SHARED_SIZE_MIN)
                settings->compact_icon_shared_size = COMPACT_ICON_SHARED_SIZE_MIN;
        } else {
            settings->compact_icon_shared_size = DEFAULT_COMPACT_ICON_SHARED_SIZE;
            defaults_were_used = true;
        }

        // Pop-out stack selection (independent of the panel cycle) + its motion/layout settings.
        const cJSON *compact_stack_types = cJSON_GetObjectItem(visual_settings, "compact_stack_types");
        for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) settings->compact_stack_type[i] = false;
        if (compact_stack_types && cJSON_IsArray(compact_stack_types)) {
            const cJSON *type_entry = nullptr;
            cJSON_ArrayForEach(type_entry, compact_stack_types) {
                if (cJSON_IsNumber(type_entry) && type_entry->valueint >= 0
                    && type_entry->valueint < COMPACT_COUNTER_TYPE_COUNT) {
                    settings->compact_stack_type[type_entry->valueint] = true;
                }
            }
        } else {
            settings->compact_stack_type[COMPACT_COUNTER_ADVANCEMENTS] = true;
            defaults_were_used = true;
        }

        settings->compact_stack_item_count = 0;
        const cJSON *compact_stack_items = cJSON_GetObjectItem(visual_settings, "compact_stack_items");
        if (compact_stack_items && cJSON_IsArray(compact_stack_items)) {
            const cJSON *item_entry = nullptr;
            cJSON_ArrayForEach(item_entry, compact_stack_items) {
                if (settings->compact_stack_item_count >= MAX_COMPACT_CYCLE_ITEMS) break;
                const cJSON *kind = cJSON_GetObjectItem(item_entry, "kind");
                const cJSON *root = cJSON_GetObjectItem(item_entry, "root");
                if (!cJSON_IsNumber(kind) || kind->valueint < 0 || kind->valueint >= COMPACT_COUNTER_TYPE_COUNT)
                    continue;
                if (!cJSON_IsString(root) || !root->valuestring || root->valuestring[0] == '\0') continue;
                CompactCycleItem *ci = &settings->compact_stack_items[settings->compact_stack_item_count];
                ci->kind = (OverlayCompactCounterType) kind->valueint;
                strncpy(ci->root_name, root->valuestring, sizeof(ci->root_name) - 1);
                ci->root_name[sizeof(ci->root_name) - 1] = '\0';
                ci->order = 0; // The stack has no order of its own; it pops as goals complete.
                settings->compact_stack_item_count++;
            }
        }

        // Whether the user has edited the Stack Content selection. A settings.json from before this key
        // existed counts as customized when its selection is anything but the old stock one (only the
        // Advancements type, no individual goals), so an existing choice is never overwritten.
        const cJSON *compact_stack_customized = cJSON_GetObjectItem(visual_settings, "compact_stack_customized");
        if (compact_stack_customized && cJSON_IsBool(compact_stack_customized)) {
            settings->compact_stack_customized = cJSON_IsTrue(compact_stack_customized);
        } else {
            bool stock = settings->compact_stack_item_count == 0;
            for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT && stock; i++)
                if (settings->compact_stack_type[i] != (i == COMPACT_COUNTER_ADVANCEMENTS)) stock = false;
            settings->compact_stack_customized = !stock;
            defaults_were_used = true;
        }

        // Which types pop on every progress increment (the rest only pop when a goal completes).
        // Stored like compact_stack_types: the array lists the enabled type indices, so an absent key
        // falls back to the default instead of reading as "none enabled".
        const cJSON *compact_stack_progress = cJSON_GetObjectItem(visual_settings, "compact_stack_pop_on_progress");
        if (compact_stack_progress && cJSON_IsArray(compact_stack_progress)) {
            for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) settings->compact_stack_pop_on_progress[i] = false;
            const cJSON *progress_entry = nullptr;
            cJSON_ArrayForEach(progress_entry, compact_stack_progress) {
                if (cJSON_IsNumber(progress_entry) && progress_entry->valueint >= 0
                    && progress_entry->valueint < COMPACT_COUNTER_TYPE_COUNT) {
                    settings->compact_stack_pop_on_progress[progress_entry->valueint] = true;
                }
            }
        } else {
            for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++)
                settings->compact_stack_pop_on_progress[i] = DEFAULT_COMPACT_STACK_POP_ON_PROGRESS;
            defaults_were_used = true;
        }

        const cJSON *compact_show_markers = cJSON_GetObjectItem(visual_settings, "compact_show_completion_markers");
        if (compact_show_markers && cJSON_IsBool(compact_show_markers)) {
            settings->compact_show_completion_markers = cJSON_IsTrue(compact_show_markers);
        } else {
            settings->compact_show_completion_markers = DEFAULT_COMPACT_SHOW_COMPLETION_MARKERS;
            defaults_were_used = true;
        }

        const cJSON *compact_stack_gap = cJSON_GetObjectItem(visual_settings, "compact_stack_row_gap");
        if (compact_stack_gap && cJSON_IsNumber(compact_stack_gap)) {
            settings->compact_stack_row_gap = (float) compact_stack_gap->valuedouble;
            if (settings->compact_stack_row_gap < COMPACT_STACK_ROW_GAP_MIN)
                settings->compact_stack_row_gap = COMPACT_STACK_ROW_GAP_MIN;
            if (settings->compact_stack_row_gap > COMPACT_STACK_ROW_GAP_MAX)
                settings->compact_stack_row_gap = COMPACT_STACK_ROW_GAP_MAX;
        } else {
            settings->compact_stack_row_gap = DEFAULT_COMPACT_STACK_ROW_GAP;
            defaults_were_used = true;
        }

        const cJSON *compact_stack_max = cJSON_GetObjectItem(visual_settings, "compact_stack_max_lines");
        if (compact_stack_max && cJSON_IsNumber(compact_stack_max)) {
            settings->compact_stack_max_lines = compact_stack_max->valueint;
            if (settings->compact_stack_max_lines < COMPACT_STACK_MAX_LINES_MIN)
                settings->compact_stack_max_lines = COMPACT_STACK_MAX_LINES_MIN;
            if (settings->compact_stack_max_lines > COMPACT_STACK_MAX_LINES_MAX)
                settings->compact_stack_max_lines = COMPACT_STACK_MAX_LINES_MAX;
        } else {
            settings->compact_stack_max_lines = DEFAULT_COMPACT_STACK_MAX_LINES;
            defaults_were_used = true;
        }

        const cJSON *compact_stack_hold = cJSON_GetObjectItem(visual_settings, "compact_stack_hold_time");
        if (compact_stack_hold && cJSON_IsNumber(compact_stack_hold)) {
            settings->compact_stack_hold_time = (float) compact_stack_hold->valuedouble;
            if (settings->compact_stack_hold_time < COMPACT_STACK_HOLD_TIME_MIN)
                settings->compact_stack_hold_time = COMPACT_STACK_HOLD_TIME_MIN;
            else if (settings->compact_stack_hold_time > COMPACT_STACK_HOLD_TIME_MAX)
                settings->compact_stack_hold_time = COMPACT_STACK_HOLD_TIME_MAX;
        } else {
            settings->compact_stack_hold_time = DEFAULT_COMPACT_STACK_HOLD_TIME;
            defaults_were_used = true;
        }

        const cJSON *compact_stack_replace = cJSON_GetObjectItem(visual_settings, "compact_stack_replace_enabled");
        if (compact_stack_replace && cJSON_IsBool(compact_stack_replace)) {
            settings->compact_stack_replace_enabled = cJSON_IsTrue(compact_stack_replace);
        } else {
            settings->compact_stack_replace_enabled = DEFAULT_COMPACT_STACK_REPLACE_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *compact_stack_replace_first = cJSON_GetObjectItem(visual_settings,
                                                                       "compact_stack_replace_first_time");
        if (compact_stack_replace_first && cJSON_IsNumber(compact_stack_replace_first)) {
            settings->compact_stack_replace_first_time = (float) compact_stack_replace_first->valuedouble;
        } else {
            // A config from before this setting can have any hold time, so it gets the default's share of
            // it: the fixed default could leave the parent next to nothing on a short one.
            settings->compact_stack_replace_first_time =
                    settings->compact_stack_hold_time *
                    (DEFAULT_COMPACT_STACK_REPLACE_FIRST_TIME / DEFAULT_COMPACT_STACK_HOLD_TIME);
            defaults_were_used = true;
        }
        // The two parts share the hold time (loaded above), so the first can never use all of it up.
        if (settings->compact_stack_replace_first_time >
            settings->compact_stack_hold_time - COMPACT_STACK_REPLACE_PART_MIN)
            settings->compact_stack_replace_first_time =
                    settings->compact_stack_hold_time - COMPACT_STACK_REPLACE_PART_MIN;
        if (settings->compact_stack_replace_first_time < COMPACT_STACK_REPLACE_PART_MIN)
            settings->compact_stack_replace_first_time = COMPACT_STACK_REPLACE_PART_MIN;

        const cJSON *compact_stack_swap_fade = cJSON_GetObjectItem(visual_settings, "compact_stack_swap_fade_time");
        if (compact_stack_swap_fade && cJSON_IsNumber(compact_stack_swap_fade)) {
            settings->compact_stack_swap_fade_time = (float) compact_stack_swap_fade->valuedouble;
            if (settings->compact_stack_swap_fade_time < COMPACT_STACK_SWAP_FADE_TIME_MIN)
                settings->compact_stack_swap_fade_time = COMPACT_STACK_SWAP_FADE_TIME_MIN;
            if (settings->compact_stack_swap_fade_time > COMPACT_STACK_SWAP_FADE_TIME_MAX)
                settings->compact_stack_swap_fade_time = COMPACT_STACK_SWAP_FADE_TIME_MAX;
        } else {
            settings->compact_stack_swap_fade_time = DEFAULT_COMPACT_STACK_SWAP_FADE_TIME;
            defaults_were_used = true;
        }

        const cJSON *compact_stack_rise = cJSON_GetObjectItem(visual_settings, "compact_stack_rise_time");
        if (compact_stack_rise && cJSON_IsNumber(compact_stack_rise)) {
            settings->compact_stack_rise_time = (float) compact_stack_rise->valuedouble;
            if (settings->compact_stack_rise_time < COMPACT_STACK_RISE_TIME_MIN)
                settings->compact_stack_rise_time = COMPACT_STACK_RISE_TIME_MIN;
            if (settings->compact_stack_rise_time > COMPACT_STACK_RISE_TIME_MAX)
                settings->compact_stack_rise_time = COMPACT_STACK_RISE_TIME_MAX;
        } else {
            settings->compact_stack_rise_time = DEFAULT_COMPACT_STACK_RISE_TIME;
            defaults_were_used = true;
        }

        const cJSON *compact_stack_fade_on = cJSON_GetObjectItem(visual_settings, "compact_stack_fade_enabled");
        if (compact_stack_fade_on && cJSON_IsBool(compact_stack_fade_on)) {
            settings->compact_stack_fade_enabled = cJSON_IsTrue(compact_stack_fade_on);
        } else {
            settings->compact_stack_fade_enabled = DEFAULT_COMPACT_STACK_FADE_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *compact_stack_fade = cJSON_GetObjectItem(visual_settings, "compact_stack_fade_time");
        if (compact_stack_fade && cJSON_IsNumber(compact_stack_fade)) {
            settings->compact_stack_fade_time = (float) compact_stack_fade->valuedouble;
            if (settings->compact_stack_fade_time < COMPACT_STACK_FADE_TIME_MIN)
                settings->compact_stack_fade_time = COMPACT_STACK_FADE_TIME_MIN;
            if (settings->compact_stack_fade_time > COMPACT_STACK_FADE_TIME_MAX)
                settings->compact_stack_fade_time = COMPACT_STACK_FADE_TIME_MAX;
        } else {
            settings->compact_stack_fade_time = DEFAULT_COMPACT_STACK_FADE_TIME;
            defaults_were_used = true;
        }

        const cJSON *compact_pop_icon = cJSON_GetObjectItem(visual_settings, "compact_pop_icon_size");
        if (compact_pop_icon && cJSON_IsNumber(compact_pop_icon)) {
            settings->compact_pop_icon_size = (float) compact_pop_icon->valuedouble;
            if (settings->compact_pop_icon_size < COMPACT_POP_ICON_SIZE_MIN)
                settings->compact_pop_icon_size = COMPACT_POP_ICON_SIZE_MIN;
            if (settings->compact_pop_icon_size > COMPACT_POP_ICON_SIZE_MAX)
                settings->compact_pop_icon_size = COMPACT_POP_ICON_SIZE_MAX;
        } else {
            settings->compact_pop_icon_size = DEFAULT_COMPACT_POP_ICON_SIZE;
            defaults_were_used = true;
        }

        // Bounded above by the pop icon it is drawn on, which is loaded just above. Clamping here (and
        // not only in the settings UI) keeps a hand-edited or older config from ever holding a shared
        // icon bigger than its pop icon.
        const cJSON *compact_stack_shared = cJSON_GetObjectItem(visual_settings, "compact_stack_shared_icon_size");
        if (compact_stack_shared && cJSON_IsNumber(compact_stack_shared)) {
            settings->compact_stack_shared_icon_size = (float) compact_stack_shared->valuedouble;
            if (settings->compact_stack_shared_icon_size < COMPACT_STACK_SHARED_ICON_SIZE_MIN)
                settings->compact_stack_shared_icon_size = COMPACT_STACK_SHARED_ICON_SIZE_MIN;
        } else {
            settings->compact_stack_shared_icon_size = DEFAULT_COMPACT_STACK_SHARED_ICON_SIZE;
            defaults_were_used = true;
        }
        if (settings->compact_stack_shared_icon_size > settings->compact_pop_icon_size)
            settings->compact_stack_shared_icon_size = settings->compact_pop_icon_size;

        const cJSON *compact_stack_face = cJSON_GetObjectItem(visual_settings, "compact_stack_face_size");
        if (compact_stack_face && cJSON_IsNumber(compact_stack_face)) {
            settings->compact_stack_face_size = (float) compact_stack_face->valuedouble;
            if (settings->compact_stack_face_size < COMPACT_STACK_FACE_SIZE_MIN)
                settings->compact_stack_face_size = COMPACT_STACK_FACE_SIZE_MIN;
            if (settings->compact_stack_face_size > COMPACT_STACK_FACE_SIZE_MAX)
                settings->compact_stack_face_size = COMPACT_STACK_FACE_SIZE_MAX;
        } else {
            settings->compact_stack_face_size = DEFAULT_COMPACT_STACK_FACE_SIZE;
            defaults_were_used = true;
        }

        const cJSON *compact_coop_face = cJSON_GetObjectItem(visual_settings, "compact_coop_panel_face_size");
        if (compact_coop_face && cJSON_IsNumber(compact_coop_face)) {
            settings->compact_coop_panel_face_size = (float) compact_coop_face->valuedouble;
            if (settings->compact_coop_panel_face_size < COMPACT_COOP_PANEL_FACE_SIZE_MIN)
                settings->compact_coop_panel_face_size = COMPACT_COOP_PANEL_FACE_SIZE_MIN;
            if (settings->compact_coop_panel_face_size > COMPACT_COOP_PANEL_FACE_SIZE_MAX)
                settings->compact_coop_panel_face_size = COMPACT_COOP_PANEL_FACE_SIZE_MAX;
        } else {
            settings->compact_coop_panel_face_size = DEFAULT_COMPACT_COOP_PANEL_FACE_SIZE;
            defaults_were_used = true;
        }

        const cJSON *compact_coop_face_x = cJSON_GetObjectItem(visual_settings, "compact_coop_panel_face_offset_x");
        if (compact_coop_face_x && cJSON_IsNumber(compact_coop_face_x)) {
            settings->compact_coop_panel_face_offset_x = (float) compact_coop_face_x->valuedouble;
            if (settings->compact_coop_panel_face_offset_x < COMPACT_COOP_PANEL_FACE_OFFSET_MIN)
                settings->compact_coop_panel_face_offset_x = COMPACT_COOP_PANEL_FACE_OFFSET_MIN;
            if (settings->compact_coop_panel_face_offset_x > COMPACT_COOP_PANEL_FACE_OFFSET_MAX)
                settings->compact_coop_panel_face_offset_x = COMPACT_COOP_PANEL_FACE_OFFSET_MAX;
        } else {
            settings->compact_coop_panel_face_offset_x = DEFAULT_COMPACT_COOP_PANEL_FACE_OFFSET_X;
            defaults_were_used = true;
        }

        const cJSON *compact_coop_face_y = cJSON_GetObjectItem(visual_settings, "compact_coop_panel_face_offset_y");
        if (compact_coop_face_y && cJSON_IsNumber(compact_coop_face_y)) {
            settings->compact_coop_panel_face_offset_y = (float) compact_coop_face_y->valuedouble;
            if (settings->compact_coop_panel_face_offset_y < COMPACT_COOP_PANEL_FACE_OFFSET_MIN)
                settings->compact_coop_panel_face_offset_y = COMPACT_COOP_PANEL_FACE_OFFSET_MIN;
            if (settings->compact_coop_panel_face_offset_y > COMPACT_COOP_PANEL_FACE_OFFSET_MAX)
                settings->compact_coop_panel_face_offset_y = COMPACT_COOP_PANEL_FACE_OFFSET_MAX;
        } else {
            settings->compact_coop_panel_face_offset_y = DEFAULT_COMPACT_COOP_PANEL_FACE_OFFSET_Y;
            defaults_were_used = true;
        }

        const cJSON *row1_spacing_json = cJSON_GetObjectItem(visual_settings, "overlay_row1_spacing");
        if (row1_spacing_json && cJSON_IsNumber(row1_spacing_json)) {
            settings->overlay_row1_spacing = (float) row1_spacing_json->valuedouble;
        } else {
            settings->overlay_row1_spacing = DEFAULT_OVERLAY_ROW1_SPACING;
            defaults_were_used = true;
        }

        const cJSON *row1_icon_size_json = cJSON_GetObjectItem(visual_settings, "compact_row1_icon_size");
        if (row1_icon_size_json && cJSON_IsNumber(row1_icon_size_json)) {
            settings->compact_row1_icon_size = (float) row1_icon_size_json->valuedouble;
            if (settings->compact_row1_icon_size < COMPACT_ROW1_ICON_SIZE_MIN)
                settings->compact_row1_icon_size = COMPACT_ROW1_ICON_SIZE_MIN;
            if (settings->compact_row1_icon_size > COMPACT_ROW1_ICON_SIZE_MAX)
                settings->compact_row1_icon_size = COMPACT_ROW1_ICON_SIZE_MAX;
        } else {
            settings->compact_row1_icon_size = DEFAULT_COMPACT_ROW1_ICON_SIZE;
            defaults_were_used = true;
        }

        // Now that the strip icon size is known, cap the strip's shared-parent overlay to it (it is
        // drawn ON that icon). Done here, after the if/else, so it also covers the default-fallback path
        // and a hand-edited config can't trip the Unsaved-Changes flag when the settings window opens.
        if (settings->compact_icon_shared_size > settings->compact_row1_icon_size)
            settings->compact_icon_shared_size = settings->compact_row1_icon_size;

        const cJSON *row1_shared_json = cJSON_GetObjectItem(visual_settings, "overlay_row1_shared_icon_size");
        if (row1_shared_json && cJSON_IsNumber(row1_shared_json)) {
            settings->overlay_row1_shared_icon_size = (float) row1_shared_json->valuedouble;
        } else {
            settings->overlay_row1_shared_icon_size = DEFAULT_OVERLAY_ROW1_SHARED_ICON_SIZE;
            defaults_were_used = true;
        }

        const cJSON *overlay_row1_icon_size_json = cJSON_GetObjectItem(visual_settings, "overlay_row1_icon_size");
        if (overlay_row1_icon_size_json && cJSON_IsNumber(overlay_row1_icon_size_json)) {
            settings->overlay_row1_icon_size = (float) overlay_row1_icon_size_json->valuedouble;
            if (settings->overlay_row1_icon_size < OVERLAY_ROW1_ICON_SIZE_MIN)
                settings->overlay_row1_icon_size = OVERLAY_ROW1_ICON_SIZE_MIN;
            if (settings->overlay_row1_icon_size > OVERLAY_ROW1_ICON_SIZE_MAX)
                settings->overlay_row1_icon_size = OVERLAY_ROW1_ICON_SIZE_MAX;
        } else {
            settings->overlay_row1_icon_size = DEFAULT_OVERLAY_ROW1_ICON_SIZE;
            defaults_were_used = true;
        }

        // The shared-parent overlay is drawn ON the row 1 icon, so it can never be larger.
        if (settings->overlay_row1_shared_icon_size > settings->overlay_row1_icon_size)
            settings->overlay_row1_shared_icon_size = settings->overlay_row1_icon_size;

        const cJSON *row2_bg_size_json = cJSON_GetObjectItem(visual_settings, "overlay_row2_bg_size");
        if (row2_bg_size_json && cJSON_IsNumber(row2_bg_size_json)) {
            settings->overlay_row2_bg_size = (float) row2_bg_size_json->valuedouble;
            if (settings->overlay_row2_bg_size < OVERLAY_ROW_BG_SIZE_MIN)
                settings->overlay_row2_bg_size = OVERLAY_ROW_BG_SIZE_MIN;
            if (settings->overlay_row2_bg_size > OVERLAY_ROW_BG_SIZE_MAX)
                settings->overlay_row2_bg_size = OVERLAY_ROW_BG_SIZE_MAX;
        } else {
            settings->overlay_row2_bg_size = DEFAULT_OVERLAY_ROW_BG_SIZE;
            defaults_were_used = true;
        }

        const cJSON *row3_bg_size_json = cJSON_GetObjectItem(visual_settings, "overlay_row3_bg_size");
        if (row3_bg_size_json && cJSON_IsNumber(row3_bg_size_json)) {
            settings->overlay_row3_bg_size = (float) row3_bg_size_json->valuedouble;
            if (settings->overlay_row3_bg_size < OVERLAY_ROW_BG_SIZE_MIN)
                settings->overlay_row3_bg_size = OVERLAY_ROW_BG_SIZE_MIN;
            if (settings->overlay_row3_bg_size > OVERLAY_ROW_BG_SIZE_MAX)
                settings->overlay_row3_bg_size = OVERLAY_ROW_BG_SIZE_MAX;
        } else {
            settings->overlay_row3_bg_size = DEFAULT_OVERLAY_ROW_BG_SIZE;
            defaults_were_used = true;
        }

        const cJSON *shared_keep_json = cJSON_GetObjectItem(visual_settings,
                                                                 "overlay_shared_icon_keep_redundant");
        if (shared_keep_json && cJSON_IsBool(shared_keep_json))
            settings->overlay_shared_icon_keep_redundant = cJSON_IsTrue(shared_keep_json);
        else {
            settings->overlay_shared_icon_keep_redundant = DEFAULT_OVERLAY_SHARED_ICON_KEEP_REDUNDANT;
            defaults_were_used = true;
        }

        const cJSON *row2_custom_enabled = cJSON_GetObjectItem(visual_settings, "overlay_row2_custom_spacing_enabled");
        if (row2_custom_enabled && cJSON_IsBool(row2_custom_enabled))
            settings->overlay_row2_custom_spacing_enabled = cJSON_IsTrue(row2_custom_enabled);
        else {
            settings->overlay_row2_custom_spacing_enabled = DEFAULT_OVERLAY_ROW2_CUSTOM_SPACING_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *row2_custom_spacing = cJSON_GetObjectItem(visual_settings, "overlay_row2_custom_spacing");
        if (row2_custom_spacing && cJSON_IsNumber(row2_custom_spacing))
            settings->overlay_row2_custom_spacing = (float) row2_custom_spacing->valuedouble;
        else {
            settings->overlay_row2_custom_spacing = DEFAULT_OVERLAY_ROW2_CUSTOM_SPACING;
            defaults_were_used = true;
        }

        const cJSON *row3_custom_enabled = cJSON_GetObjectItem(visual_settings, "overlay_row3_custom_spacing_enabled");
        if (row3_custom_enabled && cJSON_IsBool(row3_custom_enabled))
            settings->overlay_row3_custom_spacing_enabled = cJSON_IsTrue(row3_custom_enabled);
        else {
            settings->overlay_row3_custom_spacing_enabled = DEFAULT_OVERLAY_ROW3_CUSTOM_SPACING_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *row3_custom_spacing = cJSON_GetObjectItem(visual_settings, "overlay_row3_custom_spacing");
        if (row3_custom_spacing && cJSON_IsNumber(row3_custom_spacing))
            settings->overlay_row3_custom_spacing = (float) row3_custom_spacing->valuedouble;
        else {
            settings->overlay_row3_custom_spacing = DEFAULT_OVERLAY_ROW3_CUSTOM_SPACING;
            defaults_were_used = true;
        }

        // --- Load Custom Vertical Spacing (row gaps) ---
        const cJSON *vspacing_enabled = cJSON_GetObjectItem(visual_settings, "overlay_custom_vertical_spacing_enabled");
        if (vspacing_enabled && cJSON_IsBool(vspacing_enabled))
            settings->overlay_custom_vertical_spacing_enabled = cJSON_IsTrue(vspacing_enabled);
        else {
            settings->overlay_custom_vertical_spacing_enabled = DEFAULT_OVERLAY_CUSTOM_VERTICAL_SPACING_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *gap_top_row1 = cJSON_GetObjectItem(visual_settings, "overlay_gap_top_to_row1");
        if (gap_top_row1 && cJSON_IsNumber(gap_top_row1))
            settings->overlay_gap_top_to_row1 = (float) gap_top_row1->valuedouble;
        else {
            settings->overlay_gap_top_to_row1 = DEFAULT_OVERLAY_GAP_TOP_TO_ROW1;
            defaults_were_used = true;
        }

        const cJSON *gap_row1_row2 = cJSON_GetObjectItem(visual_settings, "overlay_gap_row1_to_row2");
        if (gap_row1_row2 && cJSON_IsNumber(gap_row1_row2))
            settings->overlay_gap_row1_to_row2 = (float) gap_row1_row2->valuedouble;
        else {
            settings->overlay_gap_row1_to_row2 = DEFAULT_OVERLAY_GAP_ROW1_TO_ROW2;
            defaults_were_used = true;
        }

        const cJSON *gap_row2_row3 = cJSON_GetObjectItem(visual_settings, "overlay_gap_row2_to_row3");
        if (gap_row2_row3 && cJSON_IsNumber(gap_row2_row3))
            settings->overlay_gap_row2_to_row3 = (float) gap_row2_row3->valuedouble;
        else {
            settings->overlay_gap_row2_to_row3 = DEFAULT_OVERLAY_GAP_ROW2_TO_ROW3;
            defaults_were_used = true;
        }

        const cJSON *gap_row3_bottom = cJSON_GetObjectItem(visual_settings, "overlay_gap_row3_to_bottom");
        if (gap_row3_bottom && cJSON_IsNumber(gap_row3_bottom))
            settings->overlay_gap_row3_to_bottom = (float) gap_row3_bottom->valuedouble;
        else {
            settings->overlay_gap_row3_to_bottom = DEFAULT_OVERLAY_GAP_ROW3_TO_BOTTOM;
            defaults_were_used = true;
        }

        // --- Load Per-Row Custom Scroll Speed ---
        const cJSON *row1_custom_speed_enabled = cJSON_GetObjectItem(
            visual_settings, "overlay_row1_custom_scroll_speed_enabled");
        if (row1_custom_speed_enabled && cJSON_IsBool(row1_custom_speed_enabled))
            settings->overlay_row1_custom_scroll_speed_enabled = cJSON_IsTrue(row1_custom_speed_enabled);
        else {
            settings->overlay_row1_custom_scroll_speed_enabled = DEFAULT_OVERLAY_ROW_CUSTOM_SCROLL_SPEED_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *row1_scroll_speed = cJSON_GetObjectItem(visual_settings, "overlay_row1_scroll_speed");
        if (row1_scroll_speed && cJSON_IsNumber(row1_scroll_speed)) // Speed CAN be negative (right to left)
            settings->overlay_row1_scroll_speed = (float) row1_scroll_speed->valuedouble;
        else {
            settings->overlay_row1_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
            defaults_were_used = true;
        }

        const cJSON *row2_custom_speed_enabled = cJSON_GetObjectItem(
            visual_settings, "overlay_row2_custom_scroll_speed_enabled");
        if (row2_custom_speed_enabled && cJSON_IsBool(row2_custom_speed_enabled))
            settings->overlay_row2_custom_scroll_speed_enabled = cJSON_IsTrue(row2_custom_speed_enabled);
        else {
            settings->overlay_row2_custom_scroll_speed_enabled = DEFAULT_OVERLAY_ROW_CUSTOM_SCROLL_SPEED_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *row2_scroll_speed = cJSON_GetObjectItem(visual_settings, "overlay_row2_scroll_speed");
        if (row2_scroll_speed && cJSON_IsNumber(row2_scroll_speed)) // Speed CAN be negative (right to left)
            settings->overlay_row2_scroll_speed = (float) row2_scroll_speed->valuedouble;
        else {
            settings->overlay_row2_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
            defaults_were_used = true;
        }

        const cJSON *row3_custom_speed_enabled = cJSON_GetObjectItem(
            visual_settings, "overlay_row3_custom_scroll_speed_enabled");
        if (row3_custom_speed_enabled && cJSON_IsBool(row3_custom_speed_enabled))
            settings->overlay_row3_custom_scroll_speed_enabled = cJSON_IsTrue(row3_custom_speed_enabled);
        else {
            settings->overlay_row3_custom_scroll_speed_enabled = DEFAULT_OVERLAY_ROW_CUSTOM_SCROLL_SPEED_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *row3_scroll_speed = cJSON_GetObjectItem(visual_settings, "overlay_row3_scroll_speed");
        if (row3_scroll_speed && cJSON_IsNumber(row3_scroll_speed)) // Speed CAN be negative (right to left)
            settings->overlay_row3_scroll_speed = (float) row3_scroll_speed->valuedouble;
        else {
            settings->overlay_row3_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
            defaults_were_used = true;
        }

        // --- Load Per-Row Freeze-When-Fits ---
        struct {
            const char *enabled_key;
            const char *align_key;
            bool *enabled;
            OverlayProgressTextAlignment *align;
        } freeze_fields[] = {
                    {
                        "overlay_row1_freeze_enabled", "overlay_row1_freeze_align",
                        &settings->overlay_row1_freeze_enabled, &settings->overlay_row1_freeze_align
                    },
                    {
                        "overlay_row2_freeze_enabled", "overlay_row2_freeze_align",
                        &settings->overlay_row2_freeze_enabled, &settings->overlay_row2_freeze_align
                    },
                    {
                        "overlay_row3_freeze_enabled", "overlay_row3_freeze_align",
                        &settings->overlay_row3_freeze_enabled, &settings->overlay_row3_freeze_align
                    },
                };
        for (auto &f: freeze_fields) {
            const cJSON *enabled = cJSON_GetObjectItem(visual_settings, f.enabled_key);
            if (enabled && cJSON_IsBool(enabled))
                *f.enabled = cJSON_IsTrue(enabled);
            else {
                *f.enabled = DEFAULT_OVERLAY_ROW_FREEZE_ENABLED;
                defaults_were_used = true;
            }

            const cJSON *align = cJSON_GetObjectItem(visual_settings, f.align_key);
            if (align && cJSON_IsNumber(align) && align->valueint >= OVERLAY_PROGRESS_TEXT_ALIGN_LEFT &&
                align->valueint <= OVERLAY_PROGRESS_TEXT_ALIGN_RIGHT)
                *f.align = (OverlayProgressTextAlignment) align->valueint;
            else {
                *f.align = DEFAULT_OVERLAY_ROW_FREEZE_ALIGN;
                defaults_were_used = true;
            }
        }


        // --- Load Custom Tracker Spacing ---
        const cJSON *tracker_custom_enabled_array = cJSON_GetObjectItem(
            visual_settings, "tracker_section_custom_width_enabled");
        const int saved_enabled_size = cJSON_IsArray(tracker_custom_enabled_array)
                                           ? cJSON_GetArraySize(tracker_custom_enabled_array)
                                           : 0;
        if (saved_enabled_size > 0 && saved_enabled_size <= SECTION_COUNT) {
            for (int i = 0; i < SECTION_COUNT; i++) {
                cJSON *item = (i < saved_enabled_size) ? cJSON_GetArrayItem(tracker_custom_enabled_array, i) : nullptr;
                settings->tracker_section_custom_width_enabled[i] =
                        item ? cJSON_IsTrue(item) : DEFAULT_TRACKER_SECTION_CUSTOM_WIDTH_ENABLED;
            }
            if (saved_enabled_size < SECTION_COUNT) defaults_were_used = true;
        } else {
            for (int i = 0; i < SECTION_COUNT; i++) {
                settings->tracker_section_custom_width_enabled[i] = DEFAULT_TRACKER_SECTION_CUSTOM_WIDTH_ENABLED;
            }
            defaults_were_used = true;
        }

        const cJSON *tracker_width_array = cJSON_GetObjectItem(visual_settings, "tracker_section_custom_item_width");
        const int saved_width_size = cJSON_IsArray(tracker_width_array) ? cJSON_GetArraySize(tracker_width_array) : 0;
        if (saved_width_size > 0 && saved_width_size <= SECTION_COUNT) {
            for (int i = 0; i < SECTION_COUNT; i++) {
                cJSON *item = (i < saved_width_size) ? cJSON_GetArrayItem(tracker_width_array, i) : nullptr;
                if (cJSON_IsNumber(item)) {
                    settings->tracker_section_custom_item_width[i] = (float) item->valuedouble;
                } else {
                    settings->tracker_section_custom_item_width[i] = DEFAULT_TRACKER_SECTION_ITEM_WIDTH;
                    defaults_were_used = true;
                }
            }
        } else {
            // If key is missing or wrong size, use default
            for (int i = 0; i < SECTION_COUNT; i++) {
                settings->tracker_section_custom_item_width[i] = DEFAULT_TRACKER_SECTION_ITEM_WIDTH;
            }
            defaults_were_used = true;
        }

        // Load UI Theme Colors
        if (load_color(visual_settings, "ui_text_color", &settings->ui_text_color, &DEFAULT_UI_TEXT_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_window_bg_color", &settings->ui_window_bg_color,
                       &DEFAULT_UI_WINDOW_BG_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_frame_bg_color", &settings->ui_frame_bg_color, &DEFAULT_UI_FRAME_BG_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_frame_bg_hovered_color", &settings->ui_frame_bg_hovered_color,
                       &DEFAULT_UI_FRAME_BG_HOVERED_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_frame_bg_active_color", &settings->ui_frame_bg_active_color,
                       &DEFAULT_UI_FRAME_BG_ACTIVE_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_title_bg_active_color", &settings->ui_title_bg_active_color,
                       &DEFAULT_UI_TITLE_BG_ACTIVE_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_button_color", &settings->ui_button_color, &DEFAULT_UI_BUTTON_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_button_hovered_color", &settings->ui_button_hovered_color,
                       &DEFAULT_UI_BUTTON_HOVERED_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_button_active_color", &settings->ui_button_active_color,
                       &DEFAULT_UI_BUTTON_ACTIVE_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_header_color", &settings->ui_header_color, &DEFAULT_UI_HEADER_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_header_hovered_color", &settings->ui_header_hovered_color,
                       &DEFAULT_UI_HEADER_HOVERED_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_header_active_color", &settings->ui_header_active_color,
                       &DEFAULT_UI_HEADER_ACTIVE_COLOR))
            defaults_were_used = true;
        if (load_color(visual_settings, "ui_check_mark_color", &settings->ui_check_mark_color,
                       &DEFAULT_UI_CHECK_MARK_COLOR))
            defaults_were_used = true;

        // --- Load LOD Settings ---
        const cJSON *lod_sub = cJSON_GetObjectItem(visual_settings, "lod_text_sub_threshold");
        if (lod_sub && cJSON_IsNumber(lod_sub))
            settings->lod_text_sub_threshold = (float) lod_sub->valuedouble;
        else {
            settings->lod_text_sub_threshold = DEFAULT_LOD_TEXT_SUB_THRESHOLD;
            defaults_were_used = true;
        }

        const cJSON *lod_main = cJSON_GetObjectItem(visual_settings, "lod_text_main_threshold");
        if (lod_main && cJSON_IsNumber(lod_main))
            settings->lod_text_main_threshold = (float) lod_main->valuedouble;
        else {
            settings->lod_text_main_threshold = DEFAULT_LOD_TEXT_MAIN_THRESHOLD;
            defaults_were_used = true;
        }

        const cJSON *lod_icon = cJSON_GetObjectItem(visual_settings, "lod_icon_detail_threshold");
        if (lod_icon && cJSON_IsNumber(lod_icon))
            settings->lod_icon_detail_threshold = (float) lod_icon->valuedouble;
        else {
            settings->lod_icon_detail_threshold = DEFAULT_LOD_ICON_DETAIL_THRESHOLD;
            defaults_were_used = true;
        }

        const cJSON *cb_reveal = cJSON_GetObjectItem(visual_settings, "checkbox_reveal_enabled");
        if (cb_reveal && cJSON_IsBool(cb_reveal))
            settings->checkbox_reveal_enabled = cJSON_IsTrue(cb_reveal);
        else {
            settings->checkbox_reveal_enabled = DEFAULT_CHECKBOX_REVEAL_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *cb_reveal_radius = cJSON_GetObjectItem(visual_settings, "checkbox_reveal_radius");
        if (cb_reveal_radius && cJSON_IsNumber(cb_reveal_radius))
            settings->checkbox_reveal_radius = (float) cb_reveal_radius->valuedouble;
        else {
            settings->checkbox_reveal_radius = DEFAULT_CHECKBOX_REVEAL_RADIUS;
            defaults_were_used = true;
        }

        const cJSON *text_reveal = cJSON_GetObjectItem(visual_settings, "text_reveal_enabled");
        if (text_reveal && cJSON_IsBool(text_reveal))
            settings->text_reveal_enabled = cJSON_IsTrue(text_reveal);
        else {
            settings->text_reveal_enabled = DEFAULT_TEXT_REVEAL_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *scroll_thresh = cJSON_GetObjectItem(visual_settings, "scrollable_list_threshold");
        if (scroll_thresh && cJSON_IsNumber(scroll_thresh))
            settings->scrollable_list_threshold = scroll_thresh->valueint;
        else {
            settings->scrollable_list_threshold = DEFAULT_SCROLLABLE_LIST_THRESHOLD;
            defaults_were_used = true;
        }

        // Load Scroll Speed
        const cJSON *list_speed = cJSON_GetObjectItem(visual_settings, "tracker_list_scroll_speed");
        if (list_speed && cJSON_IsNumber(list_speed))
            settings->tracker_list_scroll_speed = (float) list_speed->valuedouble;
        else {
            settings->tracker_list_scroll_speed = DEFAULT_TRACKER_LIST_SCROLL_SPEED;
            defaults_were_used = true;
        }

        const cJSON *list_incomplete_first = cJSON_GetObjectItem(visual_settings, "tracker_list_incomplete_first");
        if (list_incomplete_first && cJSON_IsBool(list_incomplete_first))
            settings->tracker_list_incomplete_first = cJSON_IsTrue(list_incomplete_first);
        else {
            settings->tracker_list_incomplete_first = DEFAULT_TRACKER_LIST_INCOMPLETE_FIRST;
            defaults_were_used = true;
        }
    } else {
        defaults_were_used = true;
        settings->overlay_row1_spacing = DEFAULT_OVERLAY_ROW1_SPACING; // Ensure default if visuals section missing
        settings->compact_row1_icon_size = DEFAULT_COMPACT_ROW1_ICON_SIZE;
        settings->overlay_row1_shared_icon_size = DEFAULT_OVERLAY_ROW1_SHARED_ICON_SIZE;
        settings->overlay_row1_icon_size = DEFAULT_OVERLAY_ROW1_ICON_SIZE;
        settings->overlay_row2_bg_size = DEFAULT_OVERLAY_ROW_BG_SIZE;
        settings->overlay_row3_bg_size = DEFAULT_OVERLAY_ROW_BG_SIZE;
        settings->overlay_shared_icon_keep_redundant = DEFAULT_OVERLAY_SHARED_ICON_KEEP_REDUNDANT;
        settings->overlay_row2_custom_spacing_enabled = DEFAULT_OVERLAY_ROW2_CUSTOM_SPACING_ENABLED;
        settings->overlay_row2_custom_spacing = DEFAULT_OVERLAY_ROW2_CUSTOM_SPACING;
        settings->overlay_row3_custom_spacing_enabled = DEFAULT_OVERLAY_ROW3_CUSTOM_SPACING_ENABLED;
        settings->overlay_row3_custom_spacing = DEFAULT_OVERLAY_ROW3_CUSTOM_SPACING;
        settings->overlay_custom_vertical_spacing_enabled = DEFAULT_OVERLAY_CUSTOM_VERTICAL_SPACING_ENABLED;
        settings->overlay_gap_top_to_row1 = DEFAULT_OVERLAY_GAP_TOP_TO_ROW1;
        settings->overlay_gap_row1_to_row2 = DEFAULT_OVERLAY_GAP_ROW1_TO_ROW2;
        settings->overlay_gap_row2_to_row3 = DEFAULT_OVERLAY_GAP_ROW2_TO_ROW3;
        settings->overlay_gap_row3_to_bottom = DEFAULT_OVERLAY_GAP_ROW3_TO_BOTTOM;
        settings->overlay_row1_custom_scroll_speed_enabled = DEFAULT_OVERLAY_ROW_CUSTOM_SCROLL_SPEED_ENABLED;
        settings->overlay_row1_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
        settings->overlay_row2_custom_scroll_speed_enabled = DEFAULT_OVERLAY_ROW_CUSTOM_SCROLL_SPEED_ENABLED;
        settings->overlay_row2_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
        settings->overlay_row3_custom_scroll_speed_enabled = DEFAULT_OVERLAY_ROW_CUSTOM_SCROLL_SPEED_ENABLED;
        settings->overlay_row3_scroll_speed = DEFAULT_OVERLAY_SCROLL_SPEED;
        settings->overlay_row1_freeze_enabled = DEFAULT_OVERLAY_ROW_FREEZE_ENABLED;
        settings->overlay_row1_freeze_align = DEFAULT_OVERLAY_ROW_FREEZE_ALIGN;
        settings->overlay_row2_freeze_enabled = DEFAULT_OVERLAY_ROW_FREEZE_ENABLED;
        settings->overlay_row2_freeze_align = DEFAULT_OVERLAY_ROW_FREEZE_ALIGN;
        settings->overlay_row3_freeze_enabled = DEFAULT_OVERLAY_ROW_FREEZE_ENABLED;
        settings->overlay_row3_freeze_align = DEFAULT_OVERLAY_ROW_FREEZE_ALIGN;

        settings->tracker_vertical_spacing = DEFAULT_TRACKER_VERTICAL_SPACING;
        settings->tracker_criteria_vertical_spacing = DEFAULT_TRACKER_CRITERIA_VERTICAL_SPACING;

        settings->lod_text_sub_threshold = DEFAULT_LOD_TEXT_SUB_THRESHOLD;
        settings->lod_text_main_threshold = DEFAULT_LOD_TEXT_MAIN_THRESHOLD;
        settings->lod_icon_detail_threshold = DEFAULT_LOD_ICON_DETAIL_THRESHOLD;
        settings->checkbox_reveal_enabled = DEFAULT_CHECKBOX_REVEAL_ENABLED;
        settings->checkbox_reveal_radius = DEFAULT_CHECKBOX_REVEAL_RADIUS;
        settings->text_reveal_enabled = DEFAULT_TEXT_REVEAL_ENABLED;

        settings->scrollable_list_threshold = DEFAULT_SCROLLABLE_LIST_THRESHOLD;
        settings->tracker_list_scroll_speed = DEFAULT_TRACKER_LIST_SCROLL_SPEED;
        settings->tracker_list_incomplete_first = DEFAULT_TRACKER_LIST_INCOMPLETE_FIRST;

        // Custom Tracker Spacing Defaults
        for (int i = 0; i < SECTION_COUNT; i++) {
            settings->tracker_section_custom_width_enabled[i] = DEFAULT_TRACKER_SECTION_CUSTOM_WIDTH_ENABLED;
            settings->tracker_section_custom_item_width[i] = DEFAULT_TRACKER_SECTION_ITEM_WIDTH;
        }

        // --- Ensure defaults if visuals missing ---
        strncpy(settings->adv_bg_path, DEFAULT_ADV_BG_PATH, sizeof(settings->adv_bg_path) - 1);
        settings->adv_bg_path[sizeof(settings->adv_bg_path) - 1] = '\0';
        strncpy(settings->adv_bg_half_done_path, DEFAULT_ADV_BG_HALF_DONE_PATH,
                sizeof(settings->adv_bg_half_done_path) - 1);
        settings->adv_bg_half_done_path[sizeof(settings->adv_bg_half_done_path) - 1] = '\0';
        strncpy(settings->adv_bg_done_path, DEFAULT_ADV_BG_DONE_PATH, sizeof(settings->adv_bg_done_path) - 1);
        settings->adv_bg_done_path[sizeof(settings->adv_bg_done_path) - 1] = '\0';
        settings->overlay_custom_bg_enabled = DEFAULT_OVERLAY_CUSTOM_BG_ENABLED;
        settings->overlay_bg_alternate_enabled = DEFAULT_OVERLAY_BG_ALTERNATE_ENABLED;
        snprintf(settings->overlay_adv_bg_path, sizeof(settings->overlay_adv_bg_path), "%s",
                 DEFAULT_ADV_BG_PATH);
        snprintf(settings->overlay_adv_bg_half_done_path, sizeof(settings->overlay_adv_bg_half_done_path), "%s",
                 DEFAULT_ADV_BG_HALF_DONE_PATH);
        snprintf(settings->overlay_adv_bg_done_path, sizeof(settings->overlay_adv_bg_done_path), "%s",
                 DEFAULT_ADV_BG_DONE_PATH);
        snprintf(settings->overlay_adv_bg_alternate_path, sizeof(settings->overlay_adv_bg_alternate_path), "%s",
                 DEFAULT_OVERLAY_ADV_BG_ALTERNATE_PATH);
        snprintf(settings->overlay_adv_bg_alternate_half_done_path,
                 sizeof(settings->overlay_adv_bg_alternate_half_done_path), "%s",
                 DEFAULT_OVERLAY_ADV_BG_ALTERNATE_HALF_DONE_PATH);
        snprintf(settings->overlay_adv_bg_alternate_done_path,
                 sizeof(settings->overlay_adv_bg_alternate_done_path), "%s",
                 DEFAULT_OVERLAY_ADV_BG_ALTERNATE_DONE_PATH);

        settings->adv_icon_size = DEFAULT_ADV_ICON_SIZE;
        settings->adv_icon_offset_x = DEFAULT_ADV_ICON_OFFSET_X;
        settings->adv_icon_offset_y = DEFAULT_ADV_ICON_OFFSET_Y;
        settings->tracker_shared_icon_size = DEFAULT_TRACKER_SHARED_ICON_SIZE;
        settings->tracker_shared_icon_keep_redundant = DEFAULT_TRACKER_SHARED_ICON_KEEP_REDUNDANT;

        strncpy(settings->compact_panel_path, DEFAULT_COMPACT_PANEL_PATH, sizeof(settings->compact_panel_path) - 1);
        settings->compact_panel_path[sizeof(settings->compact_panel_path) - 1] = '\0';
        settings->compact_panel_inset_left = DEFAULT_COMPACT_PANEL_INSET;
        settings->compact_panel_inset_right = DEFAULT_COMPACT_PANEL_INSET;
        settings->compact_panel_inset_top = DEFAULT_COMPACT_PANEL_INSET;
        settings->compact_panel_inset_bottom = DEFAULT_COMPACT_PANEL_INSET;
        settings->compact_panel_pixel_scale = DEFAULT_COMPACT_PANEL_PIXEL_SCALE;
        settings->compact_panel_padding = DEFAULT_COMPACT_PANEL_PADDING;
        settings->compact_panel_align = DEFAULT_COMPACT_PANEL_ALIGN;
        settings->compact_panel_text_align = DEFAULT_COMPACT_PANEL_TEXT_ALIGN;
        settings->compact_panel_goal_icon = DEFAULT_COMPACT_PANEL_GOAL_ICON;
        settings->compact_use_overlay_names = DEFAULT_COMPACT_USE_OVERLAY_NAMES;
        strncpy(settings->compact_label_font_name, DEFAULT_COMPACT_LABEL_FONT,
                sizeof(settings->compact_label_font_name) - 1);
        settings->compact_label_font_name[sizeof(settings->compact_label_font_name) - 1] = '\0';
        strncpy(settings->compact_count_font_name, DEFAULT_COMPACT_COUNT_FONT,
                sizeof(settings->compact_count_font_name) - 1);
        settings->compact_count_font_name[sizeof(settings->compact_count_font_name) - 1] = '\0';
        strncpy(settings->compact_stack_font_name, DEFAULT_COMPACT_STACK_FONT,
                sizeof(settings->compact_stack_font_name) - 1);
        settings->compact_stack_font_name[sizeof(settings->compact_stack_font_name) - 1] = '\0';
        settings->compact_label_font_size = DEFAULT_COMPACT_LABEL_FONT_SIZE;
        settings->compact_count_font_size = DEFAULT_COMPACT_COUNT_FONT_SIZE;
        settings->compact_stack_font_size = DEFAULT_COMPACT_STACK_FONT_SIZE;
        settings->compact_panel_line_gap = DEFAULT_COMPACT_PANEL_LINE_GAP;
        for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) {
            settings->compact_cycle_type[i] = false;
            settings->compact_cycle_type_order[i] = 0;
        }
        settings->compact_cycle_type[COMPACT_COUNTER_ADVANCEMENTS] = true;
        settings->compact_cycle_item_count = 0;
        settings->compact_cycle_run_counter_order = 0;
        settings->compact_cycle_run_percent_order = 0;
        settings->compact_cycle_interval = DEFAULT_COMPACT_CYCLE_INTERVAL;
        settings->compact_cycle_run_counter = DEFAULT_COMPACT_CYCLE_RUN_COUNTER;
        settings->compact_cycle_run_percent = DEFAULT_COMPACT_CYCLE_RUN_PERCENT;
        settings->compact_chain_entries = DEFAULT_COMPACT_CHAIN_ENTRIES;
        strncpy(settings->compact_chain_separator, DEFAULT_COMPACT_CHAIN_SEPARATOR,
                sizeof(settings->compact_chain_separator) - 1);
        settings->compact_chain_separator[sizeof(settings->compact_chain_separator) - 1] = '\0';
        settings->compact_cycle_customized = DEFAULT_COMPACT_CYCLE_CUSTOMIZED;
        settings->compact_show_row1_icons = DEFAULT_COMPACT_SHOW_ROW1_ICONS;
        settings->compact_icon_cycle_interval = DEFAULT_COMPACT_ICON_CYCLE_INTERVAL;
        settings->compact_icon_row_gap = DEFAULT_COMPACT_ICON_ROW_GAP;
        settings->compact_row1_spacing = DEFAULT_COMPACT_ROW1_SPACING;
        settings->compact_row1_clear_animation = DEFAULT_COMPACT_ROW1_CLEAR_ANIMATION;
        settings->compact_row1_fade_enabled = DEFAULT_COMPACT_ROW1_FADE_ENABLED;
        settings->compact_row1_fade_time = DEFAULT_COMPACT_ROW1_FADE_TIME;
        settings->compact_row1_settle_time = DEFAULT_COMPACT_ROW1_SETTLE_TIME;
        settings->compact_icon_shared_size = DEFAULT_COMPACT_ICON_SHARED_SIZE;
        for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) settings->compact_stack_type[i] = false;
        settings->compact_stack_type[COMPACT_COUNTER_ADVANCEMENTS] = true;
        settings->compact_stack_item_count = 0;
        settings->compact_stack_customized = false;
        for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++)
            settings->compact_stack_pop_on_progress[i] = DEFAULT_COMPACT_STACK_POP_ON_PROGRESS;
        settings->compact_show_completion_markers = DEFAULT_COMPACT_SHOW_COMPLETION_MARKERS;
        settings->compact_stack_row_gap = DEFAULT_COMPACT_STACK_ROW_GAP;
        settings->compact_stack_max_lines = DEFAULT_COMPACT_STACK_MAX_LINES;
        settings->compact_stack_hold_time = DEFAULT_COMPACT_STACK_HOLD_TIME;
        settings->compact_stack_replace_enabled = DEFAULT_COMPACT_STACK_REPLACE_ENABLED;
        settings->compact_stack_replace_first_time = DEFAULT_COMPACT_STACK_REPLACE_FIRST_TIME;
        settings->compact_stack_swap_fade_time = DEFAULT_COMPACT_STACK_SWAP_FADE_TIME;
        settings->compact_stack_rise_time = DEFAULT_COMPACT_STACK_RISE_TIME;
        settings->compact_stack_fade_enabled = DEFAULT_COMPACT_STACK_FADE_ENABLED;
        settings->compact_stack_fade_time = DEFAULT_COMPACT_STACK_FADE_TIME;
        settings->compact_pop_icon_size = DEFAULT_COMPACT_POP_ICON_SIZE;
        settings->compact_stack_shared_icon_size = DEFAULT_COMPACT_STACK_SHARED_ICON_SIZE;
        settings->compact_stack_face_size = DEFAULT_COMPACT_STACK_FACE_SIZE;
        settings->compact_coop_panel_face_size = DEFAULT_COMPACT_COOP_PANEL_FACE_SIZE;
        settings->compact_coop_panel_face_offset_x = DEFAULT_COMPACT_COOP_PANEL_FACE_OFFSET_X;
        settings->compact_coop_panel_face_offset_y = DEFAULT_COMPACT_COOP_PANEL_FACE_OFFSET_Y;
    }

    // Load Account Settings (new top-level section; falls back to coop.local_player for migration)
    memset(&settings->local_player, 0, sizeof(settings->local_player));
    settings->account_type = DEFAULT_ACCOUNT_TYPE;
    cJSON *account_json = cJSON_GetObjectItem(json, "account");
    if (account_json && cJSON_IsObject(account_json)) {
        const cJSON *acc_type = cJSON_GetObjectItem(account_json, "type");
        if (acc_type && cJSON_IsString(acc_type) && strcmp(acc_type->valuestring, "offline") == 0)
            settings->account_type = ACCOUNT_OFFLINE;
        const cJSON *acc_uname = cJSON_GetObjectItem(account_json, "username");
        if (acc_uname && cJSON_IsString(acc_uname))
            strncpy(settings->local_player.username, acc_uname->valuestring,
                    sizeof(settings->local_player.username) - 1);
        const cJSON *acc_uuid = cJSON_GetObjectItem(account_json, "uuid");
        if (acc_uuid && cJSON_IsString(acc_uuid))
            strncpy(settings->local_player.uuid, acc_uuid->valuestring, sizeof(settings->local_player.uuid) - 1);
        const cJSON *acc_dname = cJSON_GetObjectItem(account_json, "display_name");
        if (acc_dname && cJSON_IsString(acc_dname))
            strncpy(settings->local_player.display_name, acc_dname->valuestring,
                    sizeof(settings->local_player.display_name) - 1);
    } else {
        // Migration: read from old coop.local_player location
        cJSON *coop_migration = cJSON_GetObjectItem(json, "coop");
        if (coop_migration) {
            const cJSON *local_player_json = cJSON_GetObjectItem(coop_migration, "local_player");
            if (local_player_json && cJSON_IsObject(local_player_json)) {
                const cJSON *lp_uname = cJSON_GetObjectItem(local_player_json, "username");
                if (lp_uname && cJSON_IsString(lp_uname))
                    strncpy(settings->local_player.username, lp_uname->valuestring,
                            sizeof(settings->local_player.username) - 1);
                const cJSON *lp_uuid = cJSON_GetObjectItem(local_player_json, "uuid");
                if (lp_uuid && cJSON_IsString(lp_uuid))
                    strncpy(settings->local_player.uuid, lp_uuid->valuestring, sizeof(settings->local_player.uuid) - 1);
                const cJSON *lp_dname = cJSON_GetObjectItem(local_player_json, "display_name");
                if (lp_dname && cJSON_IsString(lp_dname))
                    strncpy(settings->local_player.display_name, lp_dname->valuestring,
                            sizeof(settings->local_player.display_name) - 1);
            }
        }
    }

    // Load Co-op Settings
    cJSON *coop_settings = cJSON_GetObjectItem(json, "coop");
    if (coop_settings) {
        // Co-op enabled toggle
        const cJSON *enabled = cJSON_GetObjectItem(coop_settings, "enabled");
        if (enabled && cJSON_IsBool(enabled))
            settings->coop_enabled = cJSON_IsTrue(enabled);
        else {
            settings->coop_enabled = DEFAULT_COOP_ENABLED;
            defaults_were_used = true;
        }

        const cJSON *auto_accept = cJSON_GetObjectItem(coop_settings, "auto_accept");
        if (auto_accept && cJSON_IsBool(auto_accept))
            settings->coop_auto_accept = cJSON_IsTrue(auto_accept);
        else {
            settings->coop_auto_accept = DEFAULT_COOP_AUTO_ACCEPT;
            defaults_were_used = true;
        }

        const cJSON *read_all_save_files = cJSON_GetObjectItem(coop_settings, "read_all_save_files");
        if (read_all_save_files && cJSON_IsBool(read_all_save_files))
            settings->coop_read_all_save_files = cJSON_IsTrue(read_all_save_files);
        else {
            settings->coop_read_all_save_files = DEFAULT_COOP_READ_ALL_SAVE_FILES;
            defaults_were_used = true;
        }

        const cJSON *net_mode = cJSON_GetObjectItem(coop_settings, "network_mode");
        if (net_mode && cJSON_IsString(net_mode))
            settings->network_mode = string_to_network_mode(net_mode->valuestring);
        else {
            settings->network_mode = DEFAULT_NETWORK_MODE;
            defaults_were_used = true;
        }

        const cJSON *transport = cJSON_GetObjectItem(coop_settings, "transport");
        if (transport && cJSON_IsString(transport))
            settings->coop_transport = string_to_coop_transport(transport->valuestring);
        else {
            settings->coop_transport = DEFAULT_COOP_TRANSPORT;
            defaults_were_used = true;
        }

        // Merge settings sub-object (replaces old "goal_logic" single enum)
        const cJSON *merge_obj = cJSON_GetObjectItem(coop_settings, "merge_settings");
        if (merge_obj && cJSON_IsObject(merge_obj)) {
            const cJSON *sm = cJSON_GetObjectItem(merge_obj, "stat_merge");
            if (sm && cJSON_IsString(sm))
                settings->coop_stat_merge = string_to_coop_stat_merge(sm->valuestring);
            else {
                settings->coop_stat_merge = DEFAULT_COOP_STAT_MERGE;
                defaults_were_used = true;
            }

            const cJSON *sc = cJSON_GetObjectItem(merge_obj, "stat_checkbox");
            if (sc && cJSON_IsString(sc))
                settings->coop_stat_checkbox = string_to_coop_stat_checkbox(sc->valuestring);
            else {
                settings->coop_stat_checkbox = DEFAULT_COOP_STAT_CHECKBOX;
                defaults_were_used = true;
            }

            const cJSON *cg = cJSON_GetObjectItem(merge_obj, "custom_goal_mode");
            if (cg && cJSON_IsString(cg))
                settings->coop_custom_goal_mode = string_to_coop_custom_goal_mode(cg->valuestring);
            else {
                settings->coop_custom_goal_mode = DEFAULT_COOP_CUSTOM_GOAL_MODE;
                defaults_were_used = true;
            }
        } else {
            // Old "goal_logic" key or missing — use defaults
            settings->coop_stat_merge = DEFAULT_COOP_STAT_MERGE;
            settings->coop_stat_checkbox = DEFAULT_COOP_STAT_CHECKBOX;
            settings->coop_custom_goal_mode = DEFAULT_COOP_CUSTOM_GOAL_MODE;
            defaults_were_used = true;
        }

        // Per-user contributor face preferences (not synchronised with other lobby members)
        const cJSON *faces_obj = cJSON_GetObjectItem(coop_settings, "contributor_faces");
        if (faces_obj && cJSON_IsObject(faces_obj)) {
            const cJSON *show = cJSON_GetObjectItem(faces_obj, "show");
            settings->coop_show_contributor_faces = (show && cJSON_IsBool(show))
                                                        ? cJSON_IsTrue(show)
                                                        : DEFAULT_COOP_SHOW_FACES;
            const cJSON *corner = cJSON_GetObjectItem(faces_obj, "corner");
            settings->coop_face_corner = (corner && cJSON_IsString(corner))
                                             ? string_to_coop_face_corner(corner->valuestring)
                                             : DEFAULT_COOP_FACE_CORNER;
            const cJSON *fsz = cJSON_GetObjectItem(faces_obj, "size");
            settings->coop_face_size = (fsz && cJSON_IsNumber(fsz))
                                           ? (float) fsz->valuedouble
                                           : DEFAULT_COOP_FACE_SIZE;
            if (settings->coop_face_size < 16.0f) settings->coop_face_size = 16.0f;
            if (settings->coop_face_size > 48.0f) settings->coop_face_size = 48.0f;
            const cJSON *lod = cJSON_GetObjectItem(faces_obj, "lod_threshold");
            settings->coop_face_lod_threshold = (lod && cJSON_IsNumber(lod))
                                                    ? (float) lod->valuedouble
                                                    : DEFAULT_COOP_FACE_LOD_THRESHOLD;
            if (settings->coop_face_lod_threshold < 0.05f) settings->coop_face_lod_threshold = 0.05f;
            if (settings->coop_face_lod_threshold > 10.0f) settings->coop_face_lod_threshold = 10.0f;
        } else {
            settings->coop_show_contributor_faces = DEFAULT_COOP_SHOW_FACES;
            settings->coop_face_corner = DEFAULT_COOP_FACE_CORNER;
            settings->coop_face_size = DEFAULT_COOP_FACE_SIZE;
            settings->coop_face_lod_threshold = DEFAULT_COOP_FACE_LOD_THRESHOLD;
        }

        const cJSON *ip = cJSON_GetObjectItem(coop_settings, "host_ip");
        if (ip && cJSON_IsString(ip)) {
            strncpy(settings->host_ip, ip->valuestring, sizeof(settings->host_ip) - 1);
            settings->host_ip[sizeof(settings->host_ip) - 1] = '\0';
        } else {
            settings->host_ip[0] = '\0';
        }

        const cJSON *pub_ip = cJSON_GetObjectItem(coop_settings, "host_public_ip");
        if (pub_ip && cJSON_IsString(pub_ip)) {
            strncpy(settings->host_public_ip, pub_ip->valuestring, sizeof(settings->host_public_ip) - 1);
            settings->host_public_ip[sizeof(settings->host_public_ip) - 1] = '\0';
        } else {
            settings->host_public_ip[0] = '\0';
        }

        const cJSON *port = cJSON_GetObjectItem(coop_settings, "host_port");
        if (port && cJSON_IsString(port)) {
            strncpy(settings->host_port, port->valuestring, sizeof(settings->host_port) - 1);
            settings->host_port[sizeof(settings->host_port) - 1] = '\0';
        } else {
            strncpy(settings->host_port, DEFAULT_HOST_PORT, sizeof(settings->host_port) - 1);
            settings->host_port[sizeof(settings->host_port) - 1] = '\0';
            defaults_were_used = true;
        }

        // Load player roster
        const cJSON *roster_json = cJSON_GetObjectItem(coop_settings, "player_roster");
        settings->coop_player_count = 0;
        if (cJSON_IsArray(roster_json)) {
            cJSON *player_item;
            cJSON_ArrayForEach(player_item, roster_json) {
                if (settings->coop_player_count >= MAX_COOP_PLAYERS) break;
                CoopPlayer *p = &settings->coop_players[settings->coop_player_count];
                memset(p, 0, sizeof(CoopPlayer));

                const cJSON *uname = cJSON_GetObjectItem(player_item, "username");
                if (uname && cJSON_IsString(uname)) {
                    strncpy(p->username, uname->valuestring, sizeof(p->username) - 1);
                }
                const cJSON *uid = cJSON_GetObjectItem(player_item, "uuid");
                if (uid && cJSON_IsString(uid)) {
                    strncpy(p->uuid, uid->valuestring, sizeof(p->uuid) - 1);
                }
                const cJSON *dname = cJSON_GetObjectItem(player_item, "display_name");
                if (dname && cJSON_IsString(dname)) {
                    strncpy(p->display_name, dname->valuestring, sizeof(p->display_name) - 1);
                }
                settings->coop_player_count++;
            }
        }

        // Load advancement assignments (All-Players merged view)
        const cJSON *assign_json = cJSON_GetObjectItem(coop_settings, "advancement_assignments");
        settings->coop_adv_assignment_count = 0;
        if (cJSON_IsArray(assign_json)) {
            cJSON *assign_item;
            cJSON_ArrayForEach(assign_item, assign_json) {
                if (settings->coop_adv_assignment_count >= MAX_COOP_ADV_ASSIGNMENTS) break;
                const cJSON *adv = cJSON_GetObjectItem(assign_item, "advancement");
                const cJSON *uid = cJSON_GetObjectItem(assign_item, "uuid");
                if (!adv || !cJSON_IsString(adv) || !uid || !cJSON_IsString(uid)) continue;
                if (adv->valuestring[0] == '\0' || uid->valuestring[0] == '\0') continue;
                CoopAdvAssignment *a = &settings->coop_adv_assignments[settings->coop_adv_assignment_count];
                memset(a, 0, sizeof(CoopAdvAssignment));
                strncpy(a->advancement_root_name, adv->valuestring, sizeof(a->advancement_root_name) - 1);
                strncpy(a->owner_uuid, uid->valuestring, sizeof(a->owner_uuid) - 1);
                settings->coop_adv_assignment_count++;
            }
        }
    } else {
        defaults_were_used = true;
    }

    // Parse hotkeys
    const cJSON *hotkeys_json = cJSON_GetObjectItem(json, "hotkeys");
    if (cJSON_IsArray(hotkeys_json)) {
        cJSON *hotkey_item;
        settings->hotkey_count = 0; // Reset count before loading

        cJSON_ArrayForEach(hotkey_item, hotkeys_json) {
            if (settings->hotkey_count >= MAX_HOTKEYS) break;

            const cJSON *target = cJSON_GetObjectItem(hotkey_item, "target_goal");
            const cJSON *inc_key = cJSON_GetObjectItem(hotkey_item, "increment_key");
            const cJSON *dec_key = cJSON_GetObjectItem(hotkey_item, "decrement_key");

            if (cJSON_IsString(target) && cJSON_IsString(inc_key) && cJSON_IsString(dec_key)) {
                HotkeyBinding *hb = &settings->hotkeys[settings->hotkey_count];
                memset(hb, 0, sizeof(*hb));
                strncpy(hb->target_goal, target->valuestring, sizeof(hb->target_goal) - 1);
                hb->target_goal[sizeof(hb->target_goal) - 1] = '\0';
                strncpy(hb->increment_key, inc_key->valuestring, sizeof(hb->increment_key) - 1);
                hb->increment_key[sizeof(hb->increment_key) - 1] = '\0';
                strncpy(hb->decrement_key, dec_key->valuestring, sizeof(hb->decrement_key) - 1);
                hb->decrement_key[sizeof(hb->decrement_key) - 1] = '\0';
                strcpy(hb->toggle_key, "None");

                // Modifier, toggle and global fields are optional: settings.json files written
                // before those existed load as unmodified, window-focused counter bindings.
                const cJSON *tog_key = cJSON_GetObjectItem(hotkey_item, "toggle_key");
                if (cJSON_IsString(tog_key) && tog_key->valuestring) {
                    strncpy(hb->toggle_key, tog_key->valuestring, sizeof(hb->toggle_key) - 1);
                    hb->toggle_key[sizeof(hb->toggle_key) - 1] = '\0';
                }

                const cJSON *inc_mods = cJSON_GetObjectItem(hotkey_item, "increment_mods");
                const cJSON *dec_mods = cJSON_GetObjectItem(hotkey_item, "decrement_mods");
                const cJSON *tog_mods = cJSON_GetObjectItem(hotkey_item, "toggle_mods");
                const cJSON *is_global = cJSON_GetObjectItem(hotkey_item, "is_global");
                if (cJSON_IsNumber(inc_mods)) hb->increment_mods = (Uint16) inc_mods->valueint;
                if (cJSON_IsNumber(dec_mods)) hb->decrement_mods = (Uint16) dec_mods->valueint;
                if (cJSON_IsNumber(tog_mods)) hb->toggle_mods = (Uint16) tog_mods->valueint;
                if (cJSON_IsBool(is_global)) hb->is_global = cJSON_IsTrue(is_global);

                settings->hotkey_count++;
            }
        }
    }

    // Parse Advancely's own shortcuts. Defaults are already in place, so a settings.json written
    // before this existed - or one missing a single action - keeps the default for whatever it
    // does not mention. Unknown ids are ignored so downgrading does not corrupt anything.
    const cJSON *app_hotkeys_json = cJSON_GetObjectItem(json, "app_hotkeys");
    if (cJSON_IsObject(app_hotkeys_json)) {
        for (int i = 0; i < APP_HOTKEY_COUNT; i++) {
            const cJSON *entry = cJSON_GetObjectItem(app_hotkeys_json, APP_HOTKEY_DEFS[i].json_id);
            if (!cJSON_IsObject(entry)) continue;

            const cJSON *key = cJSON_GetObjectItem(entry, "key");
            const cJSON *mods = cJSON_GetObjectItem(entry, "mods");
            if (cJSON_IsString(key)) {
                strncpy(settings->app_hotkeys[i].key, key->valuestring, sizeof(settings->app_hotkeys[i].key) - 1);
                settings->app_hotkeys[i].key[sizeof(settings->app_hotkeys[i].key) - 1] = '\0';
                // Mods only carry meaning together with the key, so a row that names a key but no
                // mods is an unmodified binding rather than one inheriting the default's modifiers.
                settings->app_hotkeys[i].mods = cJSON_IsNumber(mods) ? (Uint16) mods->valueint : (Uint16) HOTKEY_MOD_NONE;
            }
        }
    } else {
        defaults_were_used = true;
    }

    // Load View State
    const cJSON *view_state_json = cJSON_GetObjectItem(json, "view_state");
    if (view_state_json) {
        cJSON *pan_x = cJSON_GetObjectItem(view_state_json, "pan_x");
        if (cJSON_IsNumber(pan_x)) settings->view_pan_x = (float) pan_x->valuedouble;

        cJSON *pan_y = cJSON_GetObjectItem(view_state_json, "pan_y");
        if (cJSON_IsNumber(pan_y)) settings->view_pan_y = (float) pan_y->valuedouble;

        cJSON *zoom = cJSON_GetObjectItem(view_state_json, "zoom");
        if (cJSON_IsNumber(zoom)) settings->view_zoom = (float) zoom->valuedouble;

        cJSON *locked = cJSON_GetObjectItem(view_state_json, "locked");
        if (cJSON_IsBool(locked)) settings->view_locked = cJSON_IsTrue(locked);

        cJSON *camera_locked = cJSON_GetObjectItem(view_state_json, "camera_locked");
        if (cJSON_IsBool(camera_locked)) settings->view_camera_locked = cJSON_IsTrue(camera_locked);

        cJSON *locked_width = cJSON_GetObjectItem(view_state_json, "locked_width");
        if (cJSON_IsNumber(locked_width)) settings->view_locked_width = (float) locked_width->valuedouble;

        cJSON *use_manual_layout = cJSON_GetObjectItem(view_state_json, "use_manual_layout");
        if (cJSON_IsBool(use_manual_layout)) settings->use_manual_layout = cJSON_IsTrue(use_manual_layout);

        cJSON *sweep_enabled = cJSON_GetObjectItem(view_state_json, "sweep_enabled");
        if (cJSON_IsBool(sweep_enabled)) settings->view_sweep_enabled = cJSON_IsTrue(sweep_enabled);

        cJSON *tc_show_all = cJSON_GetObjectItem(view_state_json, "template_editor_show_all");
        if (cJSON_IsBool(tc_show_all)) settings->template_editor_show_all_versions = cJSON_IsTrue(tc_show_all);
    }

    return defaults_were_used;
}

bool settings_load(AppSettings *settings) {
    // Flag to signal re-save when default values need to be written back to settings.json
    bool defaults_were_used = false;

    // Set safe defaults first by calling settings_set_defaults
    settings_set_defaults(settings);

    // Try to load and parse the settings file, read with escaping
    cJSON *json = cJSON_from_file(get_settings_file_path());

    // A transient read failure (a write landing at the same instant, antivirus or
    // cloud sync briefly locking the file) must not wipe the user's settings.
    // Retry a few times before giving up.
    for (int attempt = 0; json == nullptr && attempt < 3; attempt++) {
        SDL_Delay(40);
        json = cJSON_from_file(get_settings_file_path());
    }

    if (json == nullptr) {
        // Fall back to the last-known-good backup written by settings_save().
        char backup_path[1088];
        snprintf(backup_path, sizeof(backup_path), "%s.bak", get_settings_file_path());
        json = cJSON_from_file(backup_path);
        if (json != nullptr) {
            log_message(LOG_INFO,
                        "[SETTINGS UTILS] settings.json was unreadable; recovered from backup: %s\n",
                        backup_path);
            // Recovered values get rewritten to settings.json on the next save.
            defaults_were_used = true;
        }
    }

    if (json == nullptr) {
        log_message(LOG_ERROR, "[SETTINGS UTILS] Failed to load or parse settings file: %s. Using default settings.\n",
                    get_settings_file_path());

        // Show pop-up error message
        show_error_message("Settings Corrupted",
                           "Could not read settings.json. The file may be corrupted or missing.\n Restart Advancely then your settings have been reset to their defaults.");
        defaults_were_used = true; // The whole file is missing, so it needs to be created.
    }

    defaults_were_used |= settings_apply_json(settings, json);
    cJSON_Delete(json);
    construct_template_paths(settings);
    log_message(LOG_INFO, "[SETTINGS UTILS] Settings loaded successfully!\n");

    return defaults_were_used;
}

void settings_load_from_json(AppSettings *settings, cJSON *json) {
    if (!settings || !json) return;
    settings_apply_json(settings, json);
    construct_template_paths(settings);
}

// Writes `settings` into `root` the way settings_save() stores it on disk, according to `context`.
// Keys it does not own (e.g. stat_stage_baselines) are left as they are in `root`.
static void settings_fill_json(cJSON *root, const AppSettings *settings, const TemplateData *td,
                               SettingsSaveContext context) {
    // General settings, paths, and progress are only saved with "ALL" context
    if (context == SAVE_CONTEXT_ALL) {
        // Update top-level settings using a safe "delete then add" pattern
        cJSON_DeleteItemFromObject(root, "path_mode");
        const char *mode_str;
        switch (settings->path_mode) {
            case PATH_MODE_MANUAL: mode_str = "manual";
                break;
            case PATH_MODE_INSTANCE: mode_str = "instance";
                break;
            case PATH_MODE_FIXED_WORLD: mode_str = "fixed_world";
                break;
            case PATH_MODE_AUTO:
            default: mode_str = "auto";
                break;
        }

        // Insert that mode string into the settings.json file
        cJSON_AddItemToObject(root, "path_mode", cJSON_CreateString(mode_str));
        cJSON_DeleteItemFromObject(root, "manual_saves_path");
        cJSON_AddItemToObject(root, "manual_saves_path", cJSON_CreateString(settings->manual_saves_path));
        cJSON_DeleteItemFromObject(root, "fixed_world_path");
        cJSON_AddItemToObject(root, "fixed_world_path", cJSON_CreateString(settings->fixed_world_path));
        cJSON_DeleteItemFromObject(root, "version");
        cJSON_AddItemToObject(root, "version", cJSON_CreateString(settings->version_str));
        cJSON_DeleteItemFromObject(root, "display_version");
        cJSON_AddItemToObject(root, "display_version", cJSON_CreateString(settings->display_version_str));
        cJSON_DeleteItemFromObject(root, "category");
        cJSON_AddItemToObject(root, "category", cJSON_CreateString(settings->category));
        cJSON_DeleteItemFromObject(root, "optional_flag");
        cJSON_AddItemToObject(root, "optional_flag", cJSON_CreateString(settings->optional_flag));
        cJSON_DeleteItemFromObject(root, "category_display_name");
        cJSON_AddItemToObject(root, "category_display_name", cJSON_CreateString(settings->category_display_name));
        cJSON_DeleteItemFromObject(root, "lock_category_display_name");
        cJSON_AddItemToObject(root, "lock_category_display_name",
                              cJSON_CreateBool(settings->lock_category_display_name));
        cJSON_DeleteItemFromObject(root, "lang_flag");
        cJSON_AddItemToObject(root, "lang_flag", cJSON_CreateString(settings->lang_flag));
        cJSON_DeleteItemFromObject(root, "layout_flag");
        cJSON_AddItemToObject(root, "layout_flag", cJSON_CreateString(settings->layout_flag));

        // Run completion moved into the template files ("run_completion" section, edited in the
        // template editor); drop the keys older versions wrote here.
        cJSON_DeleteItemFromObject(root, "completion_use_adv_threshold");
        cJSON_DeleteItemFromObject(root, "completion_adv_threshold");
        cJSON_DeleteItemFromObject(root, "completion_use_percent_threshold");
        cJSON_DeleteItemFromObject(root, "completion_percent_threshold");
        cJSON_DeleteItemFromObject(root, "completion_threshold_require_both");

        // Update General Settings
        cJSON *general_obj = get_or_create_object(root, "general");

        // Update Font Settings
        cJSON_DeleteItemFromObject(general_obj, "tracker_font_name");
        cJSON_AddItemToObject(general_obj, "tracker_font_name", cJSON_CreateString(settings->tracker_font_name));
        cJSON_DeleteItemFromObject(general_obj, "tracker_font_size");
        cJSON_AddItemToObject(general_obj, "tracker_font_size", cJSON_CreateNumber(settings->tracker_font_size));
        cJSON_DeleteItemFromObject(general_obj, "tracker_sub_font_size");
        cJSON_AddItemToObject(general_obj, "tracker_sub_font_size",
                              cJSON_CreateNumber(settings->tracker_sub_font_size));
        cJSON_DeleteItemFromObject(general_obj, "tracker_ui_font_size");
        cJSON_AddItemToObject(general_obj, "tracker_ui_font_size", cJSON_CreateNumber(settings->tracker_ui_font_size));
        cJSON_DeleteItemFromObject(general_obj, "overlay_font_name");
        cJSON_AddItemToObject(general_obj, "overlay_font_name", cJSON_CreateString(settings->overlay_font_name));
        cJSON_DeleteItemFromObject(general_obj, "overlay_progress_font_size");
        cJSON_AddItemToObject(general_obj, "overlay_progress_font_size",
                              cJSON_CreateNumber(settings->overlay_progress_font_size));
        cJSON_DeleteItemFromObject(general_obj, "overlay_row_font_size");
        cJSON_AddItemToObject(general_obj, "overlay_row_font_size",
                              cJSON_CreateNumber(settings->overlay_row_font_size));
        cJSON_DeleteItemFromObject(general_obj, "ui_font_name");
        cJSON_AddItemToObject(general_obj, "ui_font_name", cJSON_CreateString(settings->ui_font_name));
        cJSON_DeleteItemFromObject(general_obj, "ui_font_size");
        cJSON_AddItemToObject(general_obj, "ui_font_size", cJSON_CreateNumber(settings->ui_font_size));

        // Add section order to general settings
        cJSON_DeleteItemFromObject(general_obj, "section_order");
        cJSON *order_array = cJSON_CreateIntArray(settings->section_order, SECTION_COUNT);
        cJSON_AddItemToObject(general_obj, "section_order", order_array);

        cJSON_DeleteItemFromObject(general_obj, "using_stats_per_world_legacy");
        cJSON_AddItemToObject(general_obj, "using_stats_per_world_legacy",
                              cJSON_CreateBool(settings->using_stats_per_world_legacy));
        cJSON_DeleteItemFromObject(general_obj, "using_hermes");
        cJSON_AddItemToObject(general_obj, "using_hermes", cJSON_CreateBool(settings->using_hermes));
        cJSON_DeleteItemFromObject(general_obj, "fps");
        cJSON_AddItemToObject(general_obj, "fps", cJSON_CreateNumber(settings->fps));
        cJSON_DeleteItemFromObject(general_obj, "overlay_fps");
        cJSON_AddItemToObject(general_obj, "overlay_fps", cJSON_CreateNumber(settings->overlay_fps));
        cJSON_DeleteItemFromObject(general_obj, "always_on_top");
        cJSON_AddItemToObject(general_obj, "always_on_top", cJSON_CreateBool(settings->tracker_always_on_top));
        // Save the new goal hiding mode as a number
        cJSON_DeleteItemFromObject(general_obj, "goal_hiding_mode");
        cJSON_AddItemToObject(general_obj, "goal_hiding_mode", cJSON_CreateNumber(settings->goal_hiding_mode));
        cJSON_DeleteItemFromObject(general_obj, "invert_hiding_mode");
        cJSON_AddItemToObject(general_obj, "invert_hiding_mode", cJSON_CreateBool(settings->invert_hiding_mode));
        // Remove the old key to keep the settings file clean
        cJSON_DeleteItemFromObject(general_obj, "remove_completed_goals");
        cJSON_DeleteItemFromObject(general_obj, "print_debug_status");
        cJSON_AddItemToObject(general_obj, "print_debug_status", cJSON_CreateBool(settings->print_debug_status));

        // Update Overlay/Notes Settings
        cJSON_DeleteItemFromObject(general_obj, "enable_overlay");
        cJSON_AddItemToObject(general_obj, "enable_overlay", cJSON_CreateBool(settings->enable_overlay));
        cJSON_DeleteItemFromObject(general_obj, "overlay_render_mode");
        cJSON_AddItemToObject(general_obj, "overlay_render_mode", cJSON_CreateNumber(settings->overlay_render_mode));
        cJSON_DeleteItemFromObject(general_obj, "overlay_page_interval");
        cJSON_AddItemToObject(general_obj, "overlay_page_interval",
                              cJSON_CreateNumber(settings->overlay_page_interval));
        cJSON_DeleteItemFromObject(general_obj, "overlay_page_align");
        cJSON_AddItemToObject(general_obj, "overlay_page_align", cJSON_CreateNumber(settings->overlay_page_align));
        cJSON_DeleteItemFromObject(general_obj, "overlay_scroll_speed");
        cJSON_AddItemToObject(general_obj, "overlay_scroll_speed", cJSON_CreateNumber(settings->overlay_scroll_speed));
        cJSON_DeleteItemFromObject(general_obj, "overlay_progress_text_align");
        cJSON_AddItemToObject(general_obj, "overlay_progress_text_align",
                              cJSON_CreateString(overlay_text_align_to_string(settings->overlay_progress_text_align)));
        cJSON_DeleteItemFromObject(general_obj, "overlay_show_row1");
        cJSON_AddItemToObject(general_obj, "overlay_show_row1", cJSON_CreateBool(settings->overlay_show_row1));
        cJSON_DeleteItemFromObject(general_obj, "overlay_row2_show_completed");
        cJSON_AddItemToObject(general_obj, "overlay_row2_show_completed",
                              cJSON_CreateBool(settings->overlay_row2_show_completed));
        cJSON_DeleteItemFromObject(general_obj, "overlay_row3_remove_completed");
        cJSON_DeleteItemFromObject(general_obj, "overlay_row3_show_completed");
        cJSON_AddItemToObject(general_obj, "overlay_row3_show_completed",
                              cJSON_CreateBool(settings->overlay_row3_show_completed));
        cJSON_DeleteItemFromObject(general_obj, "overlay_show_hidden_goals");
        cJSON_AddItemToObject(general_obj, "overlay_show_hidden_goals",
                              cJSON_CreateBool(settings->overlay_show_hidden_goals));
        for (int i = 0; i < OVERLAY_HIDDEN_TYPE_COUNT; i++) {
            cJSON_DeleteItemFromObject(general_obj, OVERLAY_HIDDEN_TYPE_KEYS[i]);
            cJSON_AddItemToObject(general_obj, OVERLAY_HIDDEN_TYPE_KEYS[i],
                                  cJSON_CreateBool(settings->overlay_show_hidden_type[i]));
        }
        cJSON_DeleteItemFromObject(general_obj, "overlay_stat_cycle_speed");
        cJSON_AddItemToObject(general_obj, "overlay_stat_cycle_speed",
                              cJSON_CreateNumber(settings->overlay_stat_cycle_speed));
        cJSON_DeleteItemFromObject(general_obj, "overlay_wrap_enabled");
        cJSON_AddItemToObject(general_obj, "overlay_wrap_enabled", cJSON_CreateBool(settings->overlay_wrap_enabled));
        cJSON_DeleteItemFromObject(general_obj, "overlay_wrap_chars");
        cJSON_AddItemToObject(general_obj, "overlay_wrap_chars", cJSON_CreateNumber(settings->overlay_wrap_chars));
        cJSON_DeleteItemFromObject(general_obj, "overlay_wrap_excluded");
        cJSON *wrap_excluded_array = cJSON_CreateArray();
        for (int i = 0; i < settings->overlay_wrap_excluded_count; i++) {
            const CompactCycleItem *ci = &settings->overlay_wrap_excluded[i];
            cJSON *item_obj = cJSON_CreateObject();
            cJSON_AddItemToObject(item_obj, "kind", cJSON_CreateNumber(ci->kind));
            cJSON_AddItemToObject(item_obj, "root", cJSON_CreateString(ci->root_name));
            cJSON_AddItemToArray(wrap_excluded_array, item_obj);
        }
        cJSON_AddItemToObject(general_obj, "overlay_wrap_excluded", wrap_excluded_array);
        cJSON_DeleteItemFromObject(general_obj, "overlay_clear_animation");
        cJSON_AddItemToObject(general_obj, "overlay_clear_animation",
                              cJSON_CreateNumber(settings->overlay_clear_animation));
        cJSON_DeleteItemFromObject(general_obj, "overlay_clear_fade_enabled");
        cJSON_AddItemToObject(general_obj, "overlay_clear_fade_enabled",
                              cJSON_CreateBool(settings->overlay_clear_fade_enabled));
        cJSON_DeleteItemFromObject(general_obj, "overlay_clear_fade_time");
        cJSON_AddItemToObject(general_obj, "overlay_clear_fade_time",
                              cJSON_CreateNumber(settings->overlay_clear_fade_time));
        cJSON_DeleteItemFromObject(general_obj, "overlay_settle_time");
        cJSON_AddItemToObject(general_obj, "overlay_settle_time",
                              cJSON_CreateNumber(settings->overlay_settle_time));
        cJSON_DeleteItemFromObject(general_obj, "notes_use_roboto_font");
        cJSON_AddItemToObject(general_obj, "notes_use_roboto_font", cJSON_CreateBool(settings->notes_use_roboto_font));
        cJSON_DeleteItemFromObject(general_obj, "per_world_notes");
        cJSON_AddItemToObject(general_obj, "per_world_notes", cJSON_CreateBool(settings->per_world_notes));
        cJSON_DeleteItemFromObject(general_obj, "check_for_updates");
        cJSON_AddItemToObject(general_obj, "check_for_updates", cJSON_CreateBool(settings->check_for_updates));
        cJSON_DeleteItemFromObject(general_obj, "show_welcome_on_startup");
        cJSON_AddItemToObject(general_obj, "show_welcome_on_startup",
                              cJSON_CreateBool(settings->show_welcome_on_startup));
        cJSON_DeleteItemFromObject(general_obj, "launch_count");
        cJSON_AddItemToObject(general_obj, "launch_count", cJSON_CreateNumber(settings->launch_count));
        cJSON_DeleteItemFromObject(general_obj, "support_prompt_shown");
        cJSON_AddItemToObject(general_obj, "support_prompt_shown",
                              cJSON_CreateBool(settings->support_prompt_shown));


        // --- Save Overlay Text Toggles ---
        cJSON_DeleteItemFromObject(general_obj, "overlay_show_world");
        cJSON_AddItemToObject(general_obj, "overlay_show_world", cJSON_CreateBool(settings->overlay_show_world));
        cJSON_DeleteItemFromObject(general_obj, "overlay_show_run_details");
        cJSON_AddItemToObject(general_obj, "overlay_show_run_details",
                              cJSON_CreateBool(settings->overlay_show_run_details));
        cJSON_DeleteItemFromObject(general_obj, "overlay_show_progress");
        cJSON_AddItemToObject(general_obj, "overlay_show_progress", cJSON_CreateBool(settings->overlay_show_progress));
        cJSON_DeleteItemFromObject(general_obj, "overlay_show_igt");
        cJSON_AddItemToObject(general_obj, "overlay_show_igt", cJSON_CreateBool(settings->overlay_show_igt));
        cJSON_DeleteItemFromObject(general_obj, "igt_unit_spacing");
        cJSON_AddItemToObject(general_obj, "igt_unit_spacing", cJSON_CreateBool(settings->igt_unit_spacing));
        cJSON_DeleteItemFromObject(general_obj, "igt_always_show_ms");
        cJSON_AddItemToObject(general_obj, "igt_always_show_ms", cJSON_CreateBool(settings->igt_always_show_ms));
        cJSON_DeleteItemFromObject(general_obj, "igt_freeze_on_completion");
        cJSON_AddItemToObject(general_obj, "igt_freeze_on_completion",
                              cJSON_CreateBool(settings->igt_freeze_on_completion));
        cJSON_DeleteItemFromObject(general_obj, "overlay_show_update_timer");
        cJSON_AddItemToObject(general_obj, "overlay_show_update_timer",
                              cJSON_CreateBool(settings->overlay_show_update_timer));
        cJSON_DeleteItemFromObject(general_obj, "overlay_progress_separator");
        cJSON_AddItemToObject(general_obj, "overlay_progress_separator",
                              cJSON_CreateString(settings->overlay_progress_separator));

        // --- Save Account Settings ---
        cJSON *account_obj = get_or_create_object(root, "account");
        cJSON_DeleteItemFromObject(account_obj, "type");
        cJSON_AddItemToObject(account_obj, "type",
                              cJSON_CreateString(settings->account_type == ACCOUNT_OFFLINE ? "offline" : "online"));
        cJSON_DeleteItemFromObject(account_obj, "username");
        cJSON_AddItemToObject(account_obj, "username", cJSON_CreateString(settings->local_player.username));
        cJSON_DeleteItemFromObject(account_obj, "uuid");
        cJSON_AddItemToObject(account_obj, "uuid", cJSON_CreateString(settings->local_player.uuid));
        cJSON_DeleteItemFromObject(account_obj, "display_name");
        cJSON_AddItemToObject(account_obj, "display_name", cJSON_CreateString(settings->local_player.display_name));

        // Remove old coop.local_player if present (migrated to account section)
        cJSON *coop_obj_migration = cJSON_GetObjectItem(root, "coop");
        if (coop_obj_migration)
            cJSON_DeleteItemFromObject(coop_obj_migration, "local_player");

        // --- Save Co-op Settings ---
        cJSON *coop_obj = get_or_create_object(root, "coop");
        cJSON_DeleteItemFromObject(coop_obj, "enabled");
        cJSON_AddItemToObject(coop_obj, "enabled", cJSON_CreateBool(settings->coop_enabled));

        cJSON_DeleteItemFromObject(coop_obj, "auto_accept");
        cJSON_AddItemToObject(coop_obj, "auto_accept", cJSON_CreateBool(settings->coop_auto_accept));

        cJSON_DeleteItemFromObject(coop_obj, "read_all_save_files");
        cJSON_AddItemToObject(coop_obj, "read_all_save_files", cJSON_CreateBool(settings->coop_read_all_save_files));

        cJSON_DeleteItemFromObject(coop_obj, "network_mode");
        cJSON_AddItemToObject(coop_obj, "network_mode",
                              cJSON_CreateString(network_mode_to_string(settings->network_mode)));
        cJSON_DeleteItemFromObject(coop_obj, "transport");
        cJSON_AddItemToObject(coop_obj, "transport",
                              cJSON_CreateString(coop_transport_to_string(settings->coop_transport)));
        // Remove old "goal_logic" key if present (backward compat cleanup)
        cJSON_DeleteItemFromObject(coop_obj, "goal_logic");

        // Save merge settings as sub-object
        cJSON_DeleteItemFromObject(coop_obj, "merge_settings");
        cJSON *merge_obj = cJSON_CreateObject();
        cJSON_AddItemToObject(merge_obj, "stat_merge",
                              cJSON_CreateString(coop_stat_merge_to_string(settings->coop_stat_merge)));
        cJSON_AddItemToObject(merge_obj, "stat_checkbox",
                              cJSON_CreateString(coop_stat_checkbox_to_string(settings->coop_stat_checkbox)));
        cJSON_AddItemToObject(merge_obj, "custom_goal_mode",
                              cJSON_CreateString(coop_custom_goal_mode_to_string(settings->coop_custom_goal_mode)));
        cJSON_AddItemToObject(coop_obj, "merge_settings", merge_obj);

        // Save per-user contributor face preferences
        cJSON_DeleteItemFromObject(coop_obj, "contributor_faces");
        cJSON *faces_obj = cJSON_CreateObject();
        cJSON_AddItemToObject(faces_obj, "show",
                              cJSON_CreateBool(settings->coop_show_contributor_faces));
        cJSON_AddItemToObject(faces_obj, "corner",
                              cJSON_CreateString(coop_face_corner_to_string(settings->coop_face_corner)));
        cJSON_AddItemToObject(faces_obj, "size", cJSON_CreateNumber(settings->coop_face_size));
        cJSON_AddItemToObject(faces_obj, "lod_threshold",
                              cJSON_CreateNumber(settings->coop_face_lod_threshold));
        cJSON_AddItemToObject(coop_obj, "contributor_faces", faces_obj);

        cJSON_DeleteItemFromObject(coop_obj, "host_ip");
        cJSON_AddItemToObject(coop_obj, "host_ip", cJSON_CreateString(settings->host_ip));
        cJSON_DeleteItemFromObject(coop_obj, "host_public_ip");
        cJSON_AddItemToObject(coop_obj, "host_public_ip", cJSON_CreateString(settings->host_public_ip));
        cJSON_DeleteItemFromObject(coop_obj, "host_port");
        cJSON_AddItemToObject(coop_obj, "host_port", cJSON_CreateString(settings->host_port));
        // Save player roster
        cJSON_DeleteItemFromObject(coop_obj, "player_roster");
        cJSON *roster_arr = cJSON_CreateArray();
        for (int i = 0; i < settings->coop_player_count && i < MAX_COOP_PLAYERS; i++) {
            cJSON *player_obj = cJSON_CreateObject();
            cJSON_AddItemToObject(player_obj, "username", cJSON_CreateString(settings->coop_players[i].username));
            cJSON_AddItemToObject(player_obj, "uuid", cJSON_CreateString(settings->coop_players[i].uuid));
            cJSON_AddItemToObject(player_obj, "display_name",
                                  cJSON_CreateString(settings->coop_players[i].display_name));
            cJSON_AddItemToArray(roster_arr, player_obj);
        }
        cJSON_AddItemToObject(coop_obj, "player_roster", roster_arr);

        // Save advancement assignments (All-Players merged view)
        cJSON_DeleteItemFromObject(coop_obj, "advancement_assignments");
        cJSON *assign_arr = cJSON_CreateArray();
        for (int i = 0; i < settings->coop_adv_assignment_count && i < MAX_COOP_ADV_ASSIGNMENTS; i++) {
            const CoopAdvAssignment *a = &settings->coop_adv_assignments[i];
            if (a->advancement_root_name[0] == '\0' || a->owner_uuid[0] == '\0') continue;
            cJSON *assign_obj = cJSON_CreateObject();
            cJSON_AddItemToObject(assign_obj, "advancement", cJSON_CreateString(a->advancement_root_name));
            cJSON_AddItemToObject(assign_obj, "uuid", cJSON_CreateString(a->owner_uuid));
            cJSON_AddItemToArray(assign_arr, assign_obj);
        }
        cJSON_AddItemToObject(coop_obj, "advancement_assignments", assign_arr);
    }


    // Update Visual Settings
    cJSON *visuals_obj = get_or_create_object(root, "visuals");
    if (context == SAVE_CONTEXT_ALL || context == SAVE_CONTEXT_TRACKER_GEOM) {
        save_window_rect(visuals_obj, "tracker_window", &settings->tracker_window);
        cJSON_DeleteItemFromObject(visuals_obj, "tracker_fullscreen");
        cJSON_AddItemToObject(visuals_obj, "tracker_fullscreen", cJSON_CreateBool(settings->tracker_fullscreen));
    }
    // overlay_window is owned by the overlay process. Only write it with an
    // explicit SAVE_CONTEXT_OVERLAY_GEOM call (from the overlay itself). Under
    // SAVE_CONTEXT_ALL the tracker's in-memory copy can be stale, so leave the
    // on-disk value untouched.
    if (context == SAVE_CONTEXT_OVERLAY_GEOM) {
        save_window_rect(visuals_obj, "overlay_window", &settings->overlay_window);
    }

    if (context == SAVE_CONTEXT_ALL) {
        save_color(visuals_obj, "tracker_bg_color", &settings->tracker_bg_color);
        save_color(visuals_obj, "overlay_bg_color", &settings->overlay_bg_color);

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_transparent");
        cJSON_AddItemToObject(visuals_obj, "overlay_transparent", cJSON_CreateBool(settings->overlay_transparent));

        save_color(visuals_obj, "text_color", &settings->text_color);
        save_color(visuals_obj, "overlay_text_color", &settings->overlay_text_color);

        cJSON_DeleteItemFromObject(visuals_obj, "tracker_vertical_spacing");
        cJSON_AddItemToObject(visuals_obj, "tracker_vertical_spacing",
                              cJSON_CreateNumber(settings->tracker_vertical_spacing));

        cJSON_DeleteItemFromObject(visuals_obj, "tracker_criteria_vertical_spacing");
        cJSON_AddItemToObject(visuals_obj, "tracker_criteria_vertical_spacing",
                              cJSON_CreateNumber(settings->tracker_criteria_vertical_spacing));

        // --- Save Background Paths ---
        cJSON_DeleteItemFromObject(visuals_obj, "adv_bg_path");
        cJSON_AddItemToObject(visuals_obj, "adv_bg_path", cJSON_CreateString(settings->adv_bg_path));
        cJSON_DeleteItemFromObject(visuals_obj, "adv_bg_half_done_path");
        cJSON_AddItemToObject(visuals_obj, "adv_bg_half_done_path",
                              cJSON_CreateString(settings->adv_bg_half_done_path));
        cJSON_DeleteItemFromObject(visuals_obj, "adv_bg_done_path");
        cJSON_AddItemToObject(visuals_obj, "adv_bg_done_path", cJSON_CreateString(settings->adv_bg_done_path));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_custom_bg_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_custom_bg_enabled",
                              cJSON_CreateBool(settings->overlay_custom_bg_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_adv_bg_path");
        cJSON_AddItemToObject(visuals_obj, "overlay_adv_bg_path",
                              cJSON_CreateString(settings->overlay_adv_bg_path));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_adv_bg_half_done_path");
        cJSON_AddItemToObject(visuals_obj, "overlay_adv_bg_half_done_path",
                              cJSON_CreateString(settings->overlay_adv_bg_half_done_path));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_adv_bg_done_path");
        cJSON_AddItemToObject(visuals_obj, "overlay_adv_bg_done_path",
                              cJSON_CreateString(settings->overlay_adv_bg_done_path));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_bg_alternate_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_bg_alternate_enabled",
                              cJSON_CreateBool(settings->overlay_bg_alternate_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_adv_bg_alternate_path");
        cJSON_AddItemToObject(visuals_obj, "overlay_adv_bg_alternate_path",
                              cJSON_CreateString(settings->overlay_adv_bg_alternate_path));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_adv_bg_alternate_half_done_path");
        cJSON_AddItemToObject(visuals_obj, "overlay_adv_bg_alternate_half_done_path",
                              cJSON_CreateString(settings->overlay_adv_bg_alternate_half_done_path));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_adv_bg_alternate_done_path");
        cJSON_AddItemToObject(visuals_obj, "overlay_adv_bg_alternate_done_path",
                              cJSON_CreateString(settings->overlay_adv_bg_alternate_done_path));

        // --- Save Icon size and position within the background texture ---
        cJSON_DeleteItemFromObject(visuals_obj, "adv_icon_size");
        cJSON_AddItemToObject(visuals_obj, "adv_icon_size", cJSON_CreateNumber(settings->adv_icon_size));
        cJSON_DeleteItemFromObject(visuals_obj, "adv_icon_offset_x");
        cJSON_AddItemToObject(visuals_obj, "adv_icon_offset_x", cJSON_CreateNumber(settings->adv_icon_offset_x));
        cJSON_DeleteItemFromObject(visuals_obj, "adv_icon_offset_y");
        cJSON_AddItemToObject(visuals_obj, "adv_icon_offset_y", cJSON_CreateNumber(settings->adv_icon_offset_y));
        cJSON_DeleteItemFromObject(visuals_obj, "tracker_shared_icon_size");
        cJSON_AddItemToObject(visuals_obj, "tracker_shared_icon_size",
                              cJSON_CreateNumber(settings->tracker_shared_icon_size));
        cJSON_DeleteItemFromObject(visuals_obj, "tracker_shared_icon_keep_redundant");
        cJSON_AddItemToObject(visuals_obj, "tracker_shared_icon_keep_redundant",
                              cJSON_CreateBool(settings->tracker_shared_icon_keep_redundant));

        // --- Save Compact mode panel ---
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_path");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_path", cJSON_CreateString(settings->compact_panel_path));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_inset_left");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_inset_left",
                              cJSON_CreateNumber(settings->compact_panel_inset_left));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_inset_right");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_inset_right",
                              cJSON_CreateNumber(settings->compact_panel_inset_right));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_inset_top");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_inset_top",
                              cJSON_CreateNumber(settings->compact_panel_inset_top));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_inset_bottom");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_inset_bottom",
                              cJSON_CreateNumber(settings->compact_panel_inset_bottom));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_pixel_scale");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_pixel_scale",
                              cJSON_CreateNumber(settings->compact_panel_pixel_scale));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_padding");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_padding",
                              cJSON_CreateNumber(settings->compact_panel_padding));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_align");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_align",
                              cJSON_CreateNumber(settings->compact_panel_align));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_text_align");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_text_align",
                              cJSON_CreateNumber(settings->compact_panel_text_align));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_goal_icon");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_goal_icon",
                              cJSON_CreateBool(settings->compact_panel_goal_icon));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_use_overlay_names");
        cJSON_AddItemToObject(visuals_obj, "compact_use_overlay_names",
                              cJSON_CreateBool(settings->compact_use_overlay_names));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_label_font_name");
        cJSON_AddItemToObject(visuals_obj, "compact_label_font_name",
                              cJSON_CreateString(settings->compact_label_font_name));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_count_font_name");
        cJSON_AddItemToObject(visuals_obj, "compact_count_font_name",
                              cJSON_CreateString(settings->compact_count_font_name));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_font_name");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_font_name",
                              cJSON_CreateString(settings->compact_stack_font_name));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_label_font_size");
        cJSON_AddItemToObject(visuals_obj, "compact_label_font_size",
                              cJSON_CreateNumber(settings->compact_label_font_size));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_count_font_size");
        cJSON_AddItemToObject(visuals_obj, "compact_count_font_size",
                              cJSON_CreateNumber(settings->compact_count_font_size));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_font_size");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_font_size",
                              cJSON_CreateNumber(settings->compact_stack_font_size));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_panel_line_gap");
        cJSON_AddItemToObject(visuals_obj, "compact_panel_line_gap",
                              cJSON_CreateNumber(settings->compact_panel_line_gap));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_cycle_types");
        cJSON_DeleteItemFromObject(visuals_obj, "compact_cycle_type_orders");
        cJSON *compact_types_array = cJSON_CreateArray();
        cJSON *compact_type_orders_array = cJSON_CreateArray();
        for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) {
            if (settings->compact_cycle_type[i]) {
                cJSON_AddItemToArray(compact_types_array, cJSON_CreateNumber(i));
                cJSON_AddItemToArray(compact_type_orders_array,
                                     cJSON_CreateNumber(settings->compact_cycle_type_order[i]));
            }
        }
        cJSON_AddItemToObject(visuals_obj, "compact_cycle_types", compact_types_array);
        cJSON_AddItemToObject(visuals_obj, "compact_cycle_type_orders", compact_type_orders_array);

        cJSON_DeleteItemFromObject(visuals_obj, "compact_cycle_items");
        cJSON *compact_items_array = cJSON_CreateArray();
        for (int i = 0; i < settings->compact_cycle_item_count; i++) {
            const CompactCycleItem *ci = &settings->compact_cycle_items[i];
            cJSON *item_obj = cJSON_CreateObject();
            cJSON_AddItemToObject(item_obj, "kind", cJSON_CreateNumber(ci->kind));
            cJSON_AddItemToObject(item_obj, "root", cJSON_CreateString(ci->root_name));
            cJSON_AddItemToObject(item_obj, "order", cJSON_CreateNumber(ci->order));
            cJSON_AddItemToArray(compact_items_array, item_obj);
        }
        cJSON_AddItemToObject(visuals_obj, "compact_cycle_items", compact_items_array);

        cJSON_DeleteItemFromObject(visuals_obj, "compact_cycle_interval");
        cJSON_AddItemToObject(visuals_obj, "compact_cycle_interval",
                              cJSON_CreateNumber(settings->compact_cycle_interval));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_cycle_run_counter");
        cJSON_AddItemToObject(visuals_obj, "compact_cycle_run_counter",
                              cJSON_CreateBool(settings->compact_cycle_run_counter));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_cycle_run_percent");
        cJSON_AddItemToObject(visuals_obj, "compact_cycle_run_percent",
                              cJSON_CreateBool(settings->compact_cycle_run_percent));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_cycle_run_counter_order");
        cJSON_AddItemToObject(visuals_obj, "compact_cycle_run_counter_order",
                              cJSON_CreateNumber(settings->compact_cycle_run_counter_order));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_cycle_run_percent_order");
        cJSON_AddItemToObject(visuals_obj, "compact_cycle_run_percent_order",
                              cJSON_CreateNumber(settings->compact_cycle_run_percent_order));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_chain_entries");
        cJSON_AddItemToObject(visuals_obj, "compact_chain_entries",
                              cJSON_CreateBool(settings->compact_chain_entries));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_chain_separator");
        cJSON_AddItemToObject(visuals_obj, "compact_chain_separator",
                              cJSON_CreateString(settings->compact_chain_separator));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_cycle_customized");
        cJSON_AddItemToObject(visuals_obj, "compact_cycle_customized",
                              cJSON_CreateBool(settings->compact_cycle_customized));

        cJSON_DeleteItemFromObject(visuals_obj, "compact_show_row1_icons");
        cJSON_AddItemToObject(visuals_obj, "compact_show_row1_icons",
                              cJSON_CreateBool(settings->compact_show_row1_icons));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_icon_cycle_interval");
        cJSON_AddItemToObject(visuals_obj, "compact_icon_cycle_interval",
                              cJSON_CreateNumber(settings->compact_icon_cycle_interval));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_icon_row_gap");
        cJSON_AddItemToObject(visuals_obj, "compact_icon_row_gap",
                              cJSON_CreateNumber(settings->compact_icon_row_gap));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_row1_spacing");
        cJSON_AddItemToObject(visuals_obj, "compact_row1_spacing",
                              cJSON_CreateNumber(settings->compact_row1_spacing));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_row1_clear_animation");
        cJSON_AddItemToObject(visuals_obj, "compact_row1_clear_animation",
                              cJSON_CreateNumber(settings->compact_row1_clear_animation));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_row1_fade_enabled");
        cJSON_AddItemToObject(visuals_obj, "compact_row1_fade_enabled",
                              cJSON_CreateBool(settings->compact_row1_fade_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_row1_fade_time");
        cJSON_AddItemToObject(visuals_obj, "compact_row1_fade_time",
                              cJSON_CreateNumber(settings->compact_row1_fade_time));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_row1_settle_time");
        cJSON_AddItemToObject(visuals_obj, "compact_row1_settle_time",
                              cJSON_CreateNumber(settings->compact_row1_settle_time));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_icon_shared_size");
        cJSON_AddItemToObject(visuals_obj, "compact_icon_shared_size",
                              cJSON_CreateNumber(settings->compact_icon_shared_size));

        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_types");
        cJSON *compact_stack_types_array = cJSON_CreateArray();
        for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) {
            if (settings->compact_stack_type[i])
                cJSON_AddItemToArray(compact_stack_types_array, cJSON_CreateNumber(i));
        }
        cJSON_AddItemToObject(visuals_obj, "compact_stack_types", compact_stack_types_array);

        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_customized");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_customized",
                              cJSON_CreateBool(settings->compact_stack_customized));

        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_items");
        cJSON *compact_stack_items_array = cJSON_CreateArray();
        for (int i = 0; i < settings->compact_stack_item_count; i++) {
            const CompactCycleItem *ci = &settings->compact_stack_items[i];
            cJSON *item_obj = cJSON_CreateObject();
            cJSON_AddItemToObject(item_obj, "kind", cJSON_CreateNumber(ci->kind));
            cJSON_AddItemToObject(item_obj, "root", cJSON_CreateString(ci->root_name));
            cJSON_AddItemToArray(compact_stack_items_array, item_obj);
        }
        cJSON_AddItemToObject(visuals_obj, "compact_stack_items", compact_stack_items_array);

        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_pop_on_progress");
        cJSON *compact_stack_progress_array = cJSON_CreateArray();
        for (int i = 0; i < COMPACT_COUNTER_TYPE_COUNT; i++) {
            if (settings->compact_stack_pop_on_progress[i])
                cJSON_AddItemToArray(compact_stack_progress_array, cJSON_CreateNumber(i));
        }
        cJSON_AddItemToObject(visuals_obj, "compact_stack_pop_on_progress", compact_stack_progress_array);

        cJSON_DeleteItemFromObject(visuals_obj, "compact_show_completion_markers");
        cJSON_AddItemToObject(visuals_obj, "compact_show_completion_markers",
                              cJSON_CreateBool(settings->compact_show_completion_markers));

        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_row_gap");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_row_gap",
                              cJSON_CreateNumber(settings->compact_stack_row_gap));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_max_lines");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_max_lines",
                              cJSON_CreateNumber(settings->compact_stack_max_lines));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_hold_time");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_hold_time",
                              cJSON_CreateNumber(settings->compact_stack_hold_time));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_replace_enabled");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_replace_enabled",
                              cJSON_CreateBool(settings->compact_stack_replace_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_replace_first_time");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_replace_first_time",
                              cJSON_CreateNumber(settings->compact_stack_replace_first_time));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_swap_fade_time");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_swap_fade_time",
                              cJSON_CreateNumber(settings->compact_stack_swap_fade_time));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_rise_time");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_rise_time",
                              cJSON_CreateNumber(settings->compact_stack_rise_time));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_fade_enabled");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_fade_enabled",
                              cJSON_CreateBool(settings->compact_stack_fade_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_fade_time");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_fade_time",
                              cJSON_CreateNumber(settings->compact_stack_fade_time));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_pop_icon_size");
        cJSON_AddItemToObject(visuals_obj, "compact_pop_icon_size",
                              cJSON_CreateNumber(settings->compact_pop_icon_size));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_shared_icon_size");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_shared_icon_size",
                              cJSON_CreateNumber(settings->compact_stack_shared_icon_size));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_stack_face_size");
        cJSON_AddItemToObject(visuals_obj, "compact_stack_face_size",
                              cJSON_CreateNumber(settings->compact_stack_face_size));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_coop_panel_face_size");
        cJSON_AddItemToObject(visuals_obj, "compact_coop_panel_face_size",
                              cJSON_CreateNumber(settings->compact_coop_panel_face_size));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_coop_panel_face_offset_x");
        cJSON_AddItemToObject(visuals_obj, "compact_coop_panel_face_offset_x",
                              cJSON_CreateNumber(settings->compact_coop_panel_face_offset_x));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_coop_panel_face_offset_y");
        cJSON_AddItemToObject(visuals_obj, "compact_coop_panel_face_offset_y",
                              cJSON_CreateNumber(settings->compact_coop_panel_face_offset_y));

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row1_spacing");
        cJSON_AddItemToObject(visuals_obj, "overlay_row1_spacing", cJSON_CreateNumber(settings->overlay_row1_spacing));
        cJSON_DeleteItemFromObject(visuals_obj, "compact_row1_icon_size");
        cJSON_AddItemToObject(visuals_obj, "compact_row1_icon_size",
                              cJSON_CreateNumber(settings->compact_row1_icon_size));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row1_shared_icon_size");
        cJSON_AddItemToObject(visuals_obj, "overlay_row1_shared_icon_size",
                              cJSON_CreateNumber(settings->overlay_row1_shared_icon_size));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row1_icon_size");
        cJSON_AddItemToObject(visuals_obj, "overlay_row1_icon_size",
                              cJSON_CreateNumber(settings->overlay_row1_icon_size));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row2_bg_size");
        cJSON_AddItemToObject(visuals_obj, "overlay_row2_bg_size",
                              cJSON_CreateNumber(settings->overlay_row2_bg_size));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row3_bg_size");
        cJSON_AddItemToObject(visuals_obj, "overlay_row3_bg_size",
                              cJSON_CreateNumber(settings->overlay_row3_bg_size));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_shared_icon_keep_redundant");
        cJSON_AddItemToObject(visuals_obj, "overlay_shared_icon_keep_redundant",
                              cJSON_CreateBool(settings->overlay_shared_icon_keep_redundant));

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row2_custom_spacing_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_row2_custom_spacing_enabled",
                              cJSON_CreateBool(settings->overlay_row2_custom_spacing_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row2_custom_spacing");
        cJSON_AddItemToObject(visuals_obj, "overlay_row2_custom_spacing",
                              cJSON_CreateNumber(settings->overlay_row2_custom_spacing));

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row3_custom_spacing_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_row3_custom_spacing_enabled",
                              cJSON_CreateBool(settings->overlay_row3_custom_spacing_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row3_custom_spacing");
        cJSON_AddItemToObject(visuals_obj, "overlay_row3_custom_spacing",
                              cJSON_CreateNumber(settings->overlay_row3_custom_spacing));

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_custom_vertical_spacing_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_custom_vertical_spacing_enabled",
                              cJSON_CreateBool(settings->overlay_custom_vertical_spacing_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_gap_top_to_row1");
        cJSON_AddItemToObject(visuals_obj, "overlay_gap_top_to_row1",
                              cJSON_CreateNumber(settings->overlay_gap_top_to_row1));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_gap_row1_to_row2");
        cJSON_AddItemToObject(visuals_obj, "overlay_gap_row1_to_row2",
                              cJSON_CreateNumber(settings->overlay_gap_row1_to_row2));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_gap_row2_to_row3");
        cJSON_AddItemToObject(visuals_obj, "overlay_gap_row2_to_row3",
                              cJSON_CreateNumber(settings->overlay_gap_row2_to_row3));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_gap_row3_to_bottom");
        cJSON_AddItemToObject(visuals_obj, "overlay_gap_row3_to_bottom",
                              cJSON_CreateNumber(settings->overlay_gap_row3_to_bottom));

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row1_custom_scroll_speed_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_row1_custom_scroll_speed_enabled",
                              cJSON_CreateBool(settings->overlay_row1_custom_scroll_speed_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row1_scroll_speed");
        cJSON_AddItemToObject(visuals_obj, "overlay_row1_scroll_speed",
                              cJSON_CreateNumber(settings->overlay_row1_scroll_speed));

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row2_custom_scroll_speed_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_row2_custom_scroll_speed_enabled",
                              cJSON_CreateBool(settings->overlay_row2_custom_scroll_speed_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row2_scroll_speed");
        cJSON_AddItemToObject(visuals_obj, "overlay_row2_scroll_speed",
                              cJSON_CreateNumber(settings->overlay_row2_scroll_speed));

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row3_custom_scroll_speed_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_row3_custom_scroll_speed_enabled",
                              cJSON_CreateBool(settings->overlay_row3_custom_scroll_speed_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row3_scroll_speed");
        cJSON_AddItemToObject(visuals_obj, "overlay_row3_scroll_speed",
                              cJSON_CreateNumber(settings->overlay_row3_scroll_speed));

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row1_freeze_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_row1_freeze_enabled",
                              cJSON_CreateBool(settings->overlay_row1_freeze_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row1_freeze_align");
        cJSON_AddItemToObject(visuals_obj, "overlay_row1_freeze_align",
                              cJSON_CreateNumber(settings->overlay_row1_freeze_align));

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row2_freeze_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_row2_freeze_enabled",
                              cJSON_CreateBool(settings->overlay_row2_freeze_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row2_freeze_align");
        cJSON_AddItemToObject(visuals_obj, "overlay_row2_freeze_align",
                              cJSON_CreateNumber(settings->overlay_row2_freeze_align));

        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row3_freeze_enabled");
        cJSON_AddItemToObject(visuals_obj, "overlay_row3_freeze_enabled",
                              cJSON_CreateBool(settings->overlay_row3_freeze_enabled));
        cJSON_DeleteItemFromObject(visuals_obj, "overlay_row3_freeze_align");
        cJSON_AddItemToObject(visuals_obj, "overlay_row3_freeze_align",
                              cJSON_CreateNumber(settings->overlay_row3_freeze_align));

        // --- Save Custom Tracker Spacing ---
        cJSON_DeleteItemFromObject(visuals_obj, "tracker_section_custom_width_enabled");
        // Manually create boolean array
        cJSON *width_enabled_array = cJSON_CreateArray();
        if (width_enabled_array) {
            for (int i = 0; i < SECTION_COUNT; i++) {
                cJSON_AddItemToArray(width_enabled_array,
                                     cJSON_CreateBool(settings->tracker_section_custom_width_enabled[i]));
            }
        }
        cJSON_AddItemToObject(visuals_obj, "tracker_section_custom_width_enabled", width_enabled_array);

        cJSON_DeleteItemFromObject(visuals_obj, "tracker_section_custom_item_width");
        cJSON *width_array = cJSON_CreateFloatArray(settings->tracker_section_custom_item_width, SECTION_COUNT);
        cJSON_AddItemToObject(visuals_obj, "tracker_section_custom_item_width", width_array);

        // UI Colors
        save_color(visuals_obj, "ui_text_color", &settings->ui_text_color);
        save_color(visuals_obj, "ui_window_bg_color", &settings->ui_window_bg_color);
        save_color(visuals_obj, "ui_frame_bg_color", &settings->ui_frame_bg_color);
        save_color(visuals_obj, "ui_frame_bg_hovered_color", &settings->ui_frame_bg_hovered_color);
        save_color(visuals_obj, "ui_frame_bg_active_color", &settings->ui_frame_bg_active_color);
        save_color(visuals_obj, "ui_title_bg_active_color", &settings->ui_title_bg_active_color);
        save_color(visuals_obj, "ui_button_color", &settings->ui_button_color);
        save_color(visuals_obj, "ui_button_hovered_color", &settings->ui_button_hovered_color);
        save_color(visuals_obj, "ui_button_active_color", &settings->ui_button_active_color);
        save_color(visuals_obj, "ui_header_color", &settings->ui_header_color);
        save_color(visuals_obj, "ui_header_hovered_color", &settings->ui_header_hovered_color);
        save_color(visuals_obj, "ui_header_active_color", &settings->ui_header_active_color);
        save_color(visuals_obj, "ui_check_mark_color", &settings->ui_check_mark_color);

        // --- Save LOD Settings ---
        cJSON_DeleteItemFromObject(visuals_obj, "lod_text_sub_threshold");
        cJSON_AddItemToObject(visuals_obj, "lod_text_sub_threshold",
                              cJSON_CreateNumber(settings->lod_text_sub_threshold));

        cJSON_DeleteItemFromObject(visuals_obj, "lod_text_main_threshold");
        cJSON_AddItemToObject(visuals_obj, "lod_text_main_threshold",
                              cJSON_CreateNumber(settings->lod_text_main_threshold));

        cJSON_DeleteItemFromObject(visuals_obj, "lod_icon_detail_threshold");
        cJSON_AddItemToObject(visuals_obj, "lod_icon_detail_threshold",
                              cJSON_CreateNumber(settings->lod_icon_detail_threshold));

        cJSON_DeleteItemFromObject(visuals_obj, "checkbox_reveal_enabled");
        cJSON_AddItemToObject(visuals_obj, "checkbox_reveal_enabled",
                              cJSON_CreateBool(settings->checkbox_reveal_enabled));

        cJSON_DeleteItemFromObject(visuals_obj, "checkbox_reveal_radius");
        cJSON_AddItemToObject(visuals_obj, "checkbox_reveal_radius",
                              cJSON_CreateNumber(settings->checkbox_reveal_radius));

        cJSON_DeleteItemFromObject(visuals_obj, "text_reveal_enabled");
        cJSON_AddItemToObject(visuals_obj, "text_reveal_enabled",
                              cJSON_CreateBool(settings->text_reveal_enabled));

        cJSON_DeleteItemFromObject(visuals_obj, "scrollable_list_threshold");
        cJSON_AddItemToObject(visuals_obj, "scrollable_list_threshold",
                              cJSON_CreateNumber(settings->scrollable_list_threshold));

        cJSON_DeleteItemFromObject(visuals_obj, "tracker_list_scroll_speed");
        cJSON_AddItemToObject(visuals_obj, "tracker_list_scroll_speed",
                              cJSON_CreateNumber(settings->tracker_list_scroll_speed));

        cJSON_DeleteItemFromObject(visuals_obj, "tracker_list_incomplete_first");
        cJSON_AddItemToObject(visuals_obj, "tracker_list_incomplete_first",
                              cJSON_CreateBool(settings->tracker_list_incomplete_first));
    }

    // Update Custom Progress if provided (per-UUID schema)
    if (td && !td->world_reading_paused) {
        const char *local_uuid = settings->local_player.uuid;
        cJSON *progress_root = get_or_create_object(root, "custom_progress");
        cJSON *progress_obj = settings_get_player_progress_subobj(progress_root, local_uuid, local_uuid);
        if (progress_obj) {
            for (int i = 0; i < td->custom_goal_count; i++) {
                TrackableItem *item = td->custom_goals[i];

                cJSON_DeleteItemFromObject(progress_obj, item->root_name);

                // 3-way logic for custom progress, -1, greater than 0, or 0 and not set
                if (item->goal == -1) {
                    // Target -1: store completion and progress as a structured object so the
                    // checkbox state and the running counter remain independent.
                    cJSON *obj = cJSON_CreateObject();
                    cJSON_AddBoolToObject(obj, "completed", item->is_manually_completed);
                    cJSON_AddNumberToObject(obj, "progress", item->progress);
                    cJSON_AddItemToObject(progress_obj, item->root_name, obj);
                } else if (item->goal > 0) {
                    cJSON_AddItemToObject(progress_obj, item->root_name, cJSON_CreateNumber(item->progress));
                } else {
                    cJSON_AddItemToObject(progress_obj, item->root_name, cJSON_CreateBool(item->is_manually_completed));
                }
            }
        }

        // Update Stat Override Progress (per-UUID schema)
        cJSON *override_root = get_or_create_object(root, "stat_progress_override");
        cJSON *override_obj = settings_get_player_progress_subobj(override_root, local_uuid, local_uuid);
        if (override_obj) {
            for (int i = 0; i < td->stat_count; i++) {
                TrackableCategory *stat_cat = td->stats[i];

                cJSON_DeleteItemFromObject(override_obj, stat_cat->root_name);
                if (stat_cat->is_manually_completed || cJSON_HasObjectItem(override_obj, stat_cat->root_name)) {
                    cJSON_AddItemToObject(override_obj, stat_cat->root_name,
                                          cJSON_CreateBool(stat_cat->is_manually_completed));
                }

                // Single-criterion stats share the parent's override entry (every read path derives the
                // lone sub-stat's state from the parent key), so a ".criteria." entry for them is
                // redundant. Only multi-criterion stats need per-sub-stat keys; for single ones we still
                // delete any stale key written by older builds.
                for (int j = 0; j < stat_cat->criteria_count; j++) {
                    TrackableItem *sub_stat = stat_cat->criteria[j];
                    char sub_stat_key[512];
                    snprintf(sub_stat_key, sizeof(sub_stat_key), "%s.criteria.%s", stat_cat->root_name,
                             sub_stat->root_name);

                    cJSON_DeleteItemFromObject(override_obj, sub_stat_key);
                    if (stat_cat->criteria_count > 1 && sub_stat->is_manually_completed) {
                        cJSON_AddItemToObject(override_obj, sub_stat_key,
                                              cJSON_CreateBool(sub_stat->is_manually_completed));
                    }
                }
            }
        }
    }

    // Hotkeys and view_state are tracker-owned state. Gating by SAVE_CONTEXT_ALL
    // prevents the overlay's OVERLAY_GEOM save from clobbering them with its
    // stale in-memory copy loaded at overlay startup.
    if (context == SAVE_CONTEXT_ALL) {
        // Update Hotkeys
        cJSON_DeleteItemFromObject(root, "hotkeys");
        cJSON *hotkeys_array = cJSON_CreateArray();
        for (int i = 0; i < settings->hotkey_count; ++i) {
            const HotkeyBinding *hb = &settings->hotkeys[i];
            if (strlen(hb->target_goal) > 0) {
                // Only save if it's a valid binding
                cJSON *hotkey_obj = cJSON_CreateObject();
                cJSON_AddStringToObject(hotkey_obj, "target_goal", hb->target_goal);
                cJSON_AddStringToObject(hotkey_obj, "increment_key", hb->increment_key);
                cJSON_AddStringToObject(hotkey_obj, "decrement_key", hb->decrement_key);
                cJSON_AddStringToObject(hotkey_obj, "toggle_key",
                                        hb->toggle_key[0] != '\0' ? hb->toggle_key : "None");
                cJSON_AddNumberToObject(hotkey_obj, "increment_mods", hb->increment_mods);
                cJSON_AddNumberToObject(hotkey_obj, "decrement_mods", hb->decrement_mods);
                cJSON_AddNumberToObject(hotkey_obj, "toggle_mods", hb->toggle_mods);
                cJSON_AddBoolToObject(hotkey_obj, "is_global", hb->is_global);
                cJSON_AddItemToArray(hotkeys_array, hotkey_obj);
            }
        }
        cJSON_AddItemToObject(root, "hotkeys", hotkeys_array);

        // Advancely's own shortcuts, keyed by their stable json id so reordering the table
        // never remaps someone's bindings.
        cJSON_DeleteItemFromObject(root, "app_hotkeys");
        cJSON *app_hotkeys_obj = cJSON_CreateObject();
        for (int i = 0; i < APP_HOTKEY_COUNT; ++i) {
            cJSON *entry = cJSON_CreateObject();
            cJSON_AddStringToObject(entry, "key", settings->app_hotkeys[i].key);
            cJSON_AddNumberToObject(entry, "mods", settings->app_hotkeys[i].mods);
            cJSON_AddItemToObject(app_hotkeys_obj, APP_HOTKEY_DEFS[i].json_id, entry);
        }
        cJSON_AddItemToObject(root, "app_hotkeys", app_hotkeys_obj);

        // Save View State
        cJSON *view_state_obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(view_state_obj, "pan_x", settings->view_pan_x);
        cJSON_AddNumberToObject(view_state_obj, "pan_y", settings->view_pan_y);
        cJSON_AddNumberToObject(view_state_obj, "zoom", settings->view_zoom);
        cJSON_AddBoolToObject(view_state_obj, "locked", settings->view_locked);
        cJSON_AddBoolToObject(view_state_obj, "camera_locked", settings->view_camera_locked);
        cJSON_AddNumberToObject(view_state_obj, "locked_width", settings->view_locked_width);
        cJSON_AddBoolToObject(view_state_obj, "use_manual_layout", settings->use_manual_layout);
        cJSON_AddBoolToObject(view_state_obj, "sweep_enabled", settings->view_sweep_enabled);
        cJSON_AddBoolToObject(view_state_obj, "template_editor_show_all",
                              settings->template_editor_show_all_versions);

        // Safely replace or add view_state
        cJSON_DeleteItemFromObject(root, "view_state");
        cJSON_AddItemToObject(root, "view_state", view_state_obj);
    }
}

static cJSON *settings_read_root_for_save(bool may_rebuild_corrupt) {
    const char *path = get_settings_file_path();
    for (int attempt = 0; attempt < 4; attempt++) {
        if (attempt > 0) SDL_Delay(40);
        cJSON *root = cJSON_from_file(path);
        if (root) return root;
        if (!path_exists(path)) return cJSON_CreateObject();
    }

    FILE *f = fopen(path, "rb");
    if (f) {
        fclose(f);
        if (may_rebuild_corrupt) {
            log_message(LOG_ERROR, "[SETTINGS UTILS] settings.json holds invalid JSON, rebuilding it: %s\n", path);
            return cJSON_CreateObject();
        }
    }
    log_message(LOG_ERROR, "[SETTINGS UTILS] Could not read %s, skipping this save so it isn't overwritten.\n",
                path);
    return nullptr;
}

void settings_save(const AppSettings *settings, const TemplateData *td, SettingsSaveContext context) {
    if (!settings) return;

    cJSON *root = settings_read_root_for_save(context == SAVE_CONTEXT_ALL);
    if (!root) return;

    settings_fill_json(root, settings, td, context);

    // Atomically write the modified JSON object to the file. A temp-file + rename
    // keeps any concurrent reader (file watcher thread, a second process) from
    // ever seeing a truncated settings.json, which is what corrupts it.
    if (cJSON_write_to_file_atomic(get_settings_file_path(), root)) {
        // Keep a last-known-good backup so an externally corrupted settings.json
        // (antivirus, cloud sync, disk error) can be recovered without resetting.
        char backup_path[1088];
        snprintf(backup_path, sizeof(backup_path), "%s.bak", get_settings_file_path());
        cJSON_write_to_file_atomic(backup_path, root);
    } else {
        log_message(LOG_ERROR, "[SETTINGS UTILS] Failed to write settings file: %s\n",
                    get_settings_file_path());
    }
    cJSON_Delete(root);
}

cJSON *settings_to_json(const AppSettings *settings) {
    if (!settings) return nullptr;
    cJSON *root = cJSON_from_file(get_settings_file_path());
    if (!root) root = cJSON_CreateObject();
    settings_fill_json(root, settings, nullptr, SAVE_CONTEXT_ALL);
    // SAVE_CONTEXT_ALL leaves overlay_window alone because the overlay owns it on disk, but the
    // settings window edits its width, so the in-memory copy is the one callers want to see.
    save_window_rect(get_or_create_object(root, "visuals"), "overlay_window", &settings->overlay_window);
    return root;
}

cJSON *settings_defaults_to_json() {
    AppSettings *defaults = new AppSettings();
    settings_set_defaults(defaults);
    cJSON *root = cJSON_CreateObject();
    settings_fill_json(root, defaults, nullptr, SAVE_CONTEXT_ALL);
    save_window_rect(get_or_create_object(root, "visuals"), "overlay_window", &defaults->overlay_window);
    delete defaults;
    return root;
}

void settings_save_overlay_width_only(int width) {
    cJSON *root = settings_read_root_for_save(false);
    if (!root) return;

    cJSON *visuals_obj = get_or_create_object(root, "visuals");
    cJSON *overlay_obj = get_or_create_object(visuals_obj, "overlay_window");
    cJSON_DeleteItemFromObject(overlay_obj, "w");
    cJSON_AddItemToObject(overlay_obj, "w", cJSON_CreateNumber(width));

    if (!cJSON_write_to_file_atomic(get_settings_file_path(), root)) {
        log_message(LOG_ERROR,
                    "[SETTINGS UTILS] Failed to write settings file for overlay width: %s\n",
                    get_settings_file_path());
    }
    cJSON_Delete(root);
}


void construct_template_base_path(const AppSettings *settings, char *out, size_t out_size) {
    if (!settings || !out || out_size == 0) return;

    // Create the filename version string by replacing '.' with '_'
    char mc_version_filename[MAX_PATH_LENGTH];
    strncpy(mc_version_filename, settings->version_str, MAX_PATH_LENGTH - 1);
    mc_version_filename[MAX_PATH_LENGTH - 1] = '\0';
    for (char *p = mc_version_filename; *p; p++) {
        if (*p == '.') *p = '_';
    }

    snprintf(out, out_size, "%s/templates/%s/%s/%s_%s%s",
             get_resources_path(),
             settings->version_str,
             settings->category,
             mc_version_filename,
             settings->category,
             settings->optional_flag);
}

void build_player_snapshot_path(const char *template_base, const char *username, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    if (!template_base || !username || username[0] == '\0') {
        out[0] = '\0';
        return;
    }

    char lower_name[128];
    size_t i = 0;
    for (; username[i] != '\0' && i < sizeof(lower_name) - 1; i++) {
        unsigned char c = (unsigned char) username[i];
        lower_name[i] = (char) ((c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c);
    }
    lower_name[i] = '\0';

    snprintf(out, out_size, "%s_%s_snapshot.json", template_base, lower_name);
}

void construct_template_paths(AppSettings *settings) {
    if (!settings) return;

    char base_path[MAX_PATH_LENGTH];
    construct_template_base_path(settings, base_path, sizeof(base_path));

    // Construct the language file suffix (e.g., "_eng" or "")
    char lang_suffix[70];
    if (settings->lang_flag[0] != '\0') {
        snprintf(lang_suffix, sizeof(lang_suffix), "_%s", settings->lang_flag);
    } else {
        lang_suffix[0] = '\0';
    }

    // Construct the layout file suffix (e.g., "_eng" or "") independently of the language flag
    char layout_suffix[70];
    if (settings->layout_flag[0] != '\0') {
        snprintf(layout_suffix, sizeof(layout_suffix), "_%s", settings->layout_flag);
    } else {
        layout_suffix[0] = '\0';
    }

    snprintf(settings->template_path, MAX_PATH_LENGTH, "%s.json", base_path);
    snprintf(settings->lang_path, MAX_PATH_LENGTH, "%s_lang%s.json", base_path, lang_suffix);
    snprintf(settings->layout_path, MAX_PATH_LENGTH, "%s_layout%s.json", base_path, layout_suffix);
    snprintf(settings->notes_path, MAX_PATH_LENGTH, "%s_notes.txt", base_path);
}
