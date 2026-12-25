// Copyright (c) 2026 LNXSeus. All Rights Reserved.
//
// This project is proprietary software. You are granted a license to use the software as-is.
// You may not copy, distribute, modify, reverse-engineer, maintain a fork, or use this software
// or its source code in any way without the express written permission of the copyright holder.
//
// Created by Linus on 24.06.2025.
//

#include <cstdio>
#include <map>
#include <string>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <unordered_map>
#include <cJSON.h>
#include <cmath>
#include <ctime>

#include "tracker.h"

#include <set>
#include <vector>
#include <unordered_set>

#include "init_sdl.h"
#include "path_utils.h"
#include "settings_utils.h" // For note related defaults as well
#include "file_utils.h" // has the cJSON_from_file function
#include "template_scanner.h" // For parse_manual_pos
#include "temp_creator_utils.h"
#include "coop_net.h"
#include "skin_cache.h"
#include "mojang_api.h"
#include "global_event_handler.h"
#include "format_utils.h"
#include "logger.h"
#include "profiler.h"
#include "main.h" // For show_error_message

#include "imgui_internal.h"
#include "combo_wheel.h"
#include "settings_search.h" // For listing the control bar in the settings search

// Helper macros for font scaling
#define SET_FONT_SCALE(size, base_size) \
do { \
scale_factor = 1.0f; /* Assign, don't declare */ \
if (base_size > 0.0f) scale_factor = size / base_size; \
ImGui::SetWindowFontScale(scale_factor); \
} while(0) // Use do-while(0) for macro safety

#define RESET_FONT_SCALE() ImGui::SetWindowFontScale(1.0f)

// Zoom range of the tracker map. The mouse wheel clamps to these and the View menu's Zoom slider
// spans exactly them, so neither way of zooming can reach a level the other cannot.
#define TRACKER_ZOOM_MIN 0.1f
#define TRACKER_ZOOM_MAX 10.0f

// A View menu opened by a shortcut is only there to show the checkbox that changed, so it holds
// this long and then fades away. One opened by clicking the button stays until it is dismissed.
#define VIEW_MENU_AUTO_CLOSE_DELAY 5.0f
#define VIEW_MENU_FADE_DURATION 0.5f
// The end of the fade stops just short of zero: ImGui hides a window whose style alpha is exactly
// 0.0f, which skips its contents, and the popup closes itself from inside those contents. This is
// far below what one 8-bit color channel can hold, so it still reads as invisible.
#define VIEW_MENU_MIN_ALPHA 0.001f

// --- Visual Layout Multi-Select State ---
// Registered draggable items for selection rectangle hit-testing (rebuilt every frame)
struct VisualLayoutItem {
    ImVec2 screen_pos; // Top-left corner on screen
    ImVec2 size; // Size on screen
    ManualPos *pos; // Pointer to the ManualPos being controlled
    CounterLinkedGoal link{}; // Identity of the goal this item belongs to (valid only if linkable)
    bool linkable = false; // True for goals that can be used as a linked-goal target
    std::string key{}; // Stable identity (goal_type/parent/root/element) so a selection can survive a
    // template reload, whose freed-and-reallocated ManualPos pointers would otherwise dangle. Empty
    // for duplicate hit-test-only entries that reuse a pointer already keyed elsewhere this frame.
    std::string element{}; // "Icon", "Text", "Progress", ... Filled alongside key, so only for the
    // items a visibility hotkey can actually act on.
    bool is_decoration = false; // link.root_name holds a decoration id rather than a goal
};

static std::vector<VisualLayoutItem> s_visual_layout_items;
static std::vector<VisualLayoutItem> s_visual_layout_items_prev; // Previous frame snapshot for lookups during rendering
static std::unordered_set<ManualPos *> s_visual_selected_items;

// Maps each draggable element to its immediate hierarchical parent element (icon -> text ->
// progress; parent icon -> criterion). nullptr parent means a top-level element. The _prev
// copy is the previous frame's complete map, used during multi-drag (the current map is only
// partially built while items render).
static std::unordered_map<ManualPos *, ManualPos *> s_visual_parent_map;
static std::unordered_map<ManualPos *, ManualPos *> s_visual_parent_map_prev;

// --- Manual-completion sweep ---
// One manual-completion checkbox exactly as it was drawn this frame. Registered only where the
// checkbox is both visible and actually clickable, so a sweep can never reach a box the user cannot
// see or is not allowed to touch (co-op read-only views, host-only modes). Rebuilt every frame, so
// the pointers only ever live for the frame that recorded them.
enum SweepTargetKind {
    SWEEP_TARGET_CUSTOM_GOAL, // item is the goal itself
    SWEEP_TARGET_STAT_PARENT, // cat's own checkbox, which forces all of its criteria
    SWEEP_TARGET_SUB_STAT // item is a criterion of cat
};

struct SweepTarget {
    SweepTargetKind kind;
    ImVec2 rect_min;
    ImVec2 rect_max;
    TrackableCategory *cat; // Parent for the two stat kinds, nullptr for custom goals
    TrackableItem *item; // Criterion or custom goal, nullptr for a stat parent
    bool is_on; // is_manually_completed when it was drawn, i.e. what the box showed
};

static std::vector<SweepTarget> s_sweep_targets;

// True while a completion sweep rectangle is being dragged, so the checkboxes it passes over do not
// also register the drag as a click on themselves.
static bool s_sweep_rect_active = false;
static ImVec2 s_sweep_rect_start = ImVec2(0.0f, 0.0f);
// Set once the drag has grown past the click threshold. Kept for the rest of the drag so a sweep
// that wanders back to where it started still counts as a sweep on release.
static bool s_sweep_rect_armed = false;

static void sweep_register_target(SweepTargetKind kind, const ImVec2 &rect_min, const ImVec2 &rect_max,
                                  TrackableCategory *cat, TrackableItem *item, bool is_on) {
    SweepTarget target{};
    target.kind = kind;
    target.rect_min = rect_min;
    target.rect_max = rect_max;
    target.cat = cat;
    target.item = item;
    target.is_on = is_on;
    s_sweep_targets.push_back(target);
}

// Walks the (previous, complete) parent hierarchy and returns true if any ancestor of `pos`
// is itself part of the current visual selection.
static bool visual_pos_has_selected_ancestor(ManualPos *pos) {
    auto it = s_visual_parent_map_prev.find(pos);
    int guard = 0;
    while (it != s_visual_parent_map_prev.end() && it->second != nullptr && guard++ < 32) {
        ManualPos *parent = it->second;
        if (s_visual_selected_items.count(parent) > 0) return true;
        it = s_visual_parent_map_prev.find(parent);
    }
    return false;
}

// Deduplicated linkable-goal identities for the current visual selection, exposed to the
// template editor so it can append them as linked goals. Rebuilt every frame while editing.
static std::vector<CounterLinkedGoal> s_visual_selected_goals;
static bool s_visual_clear_selection_requested = false;

// A template reload (e.g. after the editor's Save) frees and reallocates every ManualPos, leaving the
// raw pointers in s_visual_selected_items dangling and apt to collide with newly-allocated goals,
// which surfaces as random items appearing selected. To keep the selection intact, the selected
// items' stable keys are captured just before the reload, then matched back to fresh pointers on the
// first frame after it.
static std::unordered_set<std::string> s_visual_selected_keys_pending;
static bool s_visual_remap_after_reload = false;
// Set when the template editor's Undo asked for a specific selection rather than for the current
// one to be carried across a reload. It makes the pending keys authoritative: the capture below
// would otherwise overwrite them with the selection that is being undone.
static bool s_visual_selection_restore_requested = false;
// Keys of the currently selected elements, rebuilt once per frame while layout editing. Kept here
// rather than derived on demand because s_visual_layout_items is only complete at that one point
// in the frame, and the editor reads the selection from its own place in the loop.
static std::vector<std::string> s_visual_selected_keys_current;

// Captures the stable keys of the currently selected items so the selection can be restored after a
// template reload reallocates the underlying ManualPos objects. Must run BEFORE the old template data
// is freed; only reads pointer values (no dereference), so the soon-to-be-freed pointers are safe.
static void tracker_capture_visual_selection_for_reload(void) {
    // An Undo already said which selection this reload should land on, and that one is newer than
    // what is on screen right now. The reservation is spent here so a later reload can never be
    // hijacked by a request the map never got round to answering.
    if (s_visual_selection_restore_requested) {
        s_visual_selection_restore_requested = false;
        return;
    }
    s_visual_selected_keys_pending.clear();
    s_visual_remap_after_reload = false;
    if (s_visual_selected_items.empty()) return;
    for (const auto &item: s_visual_layout_items) {
        if (!item.key.empty() && s_visual_selected_items.count(item.pos) > 0) {
            s_visual_selected_keys_pending.insert(item.key);
        }
    }
    s_visual_remap_after_reload = !s_visual_selected_keys_pending.empty();
}

int tracker_get_visual_selected_goal_count(void) {
    return (int) s_visual_selected_goals.size();
}

const CounterLinkedGoal *tracker_get_visual_selected_goals(void) {
    return s_visual_selected_goals.data();
}

// Edit the template editor still has to carry out for the current visual selection.
static VisualEditRequest s_visual_edit_request = VISUAL_EDIT_NONE;
static std::vector<VisualEditItem> s_visual_edit_items;

VisualEditRequest tracker_get_visual_edit_request(void) {
    return s_visual_edit_request;
}

int tracker_get_visual_edit_item_count(void) {
    return (int) s_visual_edit_items.size();
}

const VisualEditItem *tracker_get_visual_edit_items(void) {
    return s_visual_edit_items.data();
}

void tracker_clear_visual_edit_request(void) {
    s_visual_edit_request = VISUAL_EDIT_NONE;
    s_visual_edit_items.clear();
}

void tracker_request_clear_visual_selection(void) {
    s_visual_clear_selection_requested = true;
}

void tracker_get_visual_selection_keys(std::vector<std::string> &out) {
    out = s_visual_selected_keys_current;
}

void tracker_restore_visual_selection_keys(const std::vector<std::string> &keys) {
    s_visual_selected_keys_pending.clear();
    s_visual_selected_keys_pending.insert(keys.begin(), keys.end());
    // Unconditionally, empty list included: selecting nothing is a state Undo has to reach.
    s_visual_remap_after_reload = true;
    s_visual_selection_restore_requested = true;
}

bool tracker_visual_selection_is_settling(void) {
    return s_visual_remap_after_reload || s_visual_selection_restore_requested;
}

// Goals the template editor asked to be selected, waiting for the frame in which they exist on the
// map. A Copy sets this: the duplicates are only there once the preview (or a save) has reloaded.
static std::vector<VisualEditItem> s_visual_pending_selection;

void tracker_request_visual_selection(const VisualEditItem *items, int count) {
    s_visual_pending_selection.clear();
    if (!items || count <= 0) return;
    s_visual_pending_selection.assign(items, items + count);
}

// Unsaved template handed over by the template editor. While these are set, tracker_load_and_parse_data
// parses copies of them instead of reading the template/lang/layout files, so the map shows the editor's
// in-memory state. Cleared when the editor saves, reverts or closes.
static cJSON *s_live_template_json = nullptr;
static cJSON *s_live_lang_json = nullptr;
static cJSON *s_live_layout_json = nullptr;

void tracker_set_live_template_override(cJSON *template_json, cJSON *lang_json, cJSON *layout_json) {
    tracker_clear_live_template_override();
    s_live_template_json = template_json;
    s_live_lang_json = lang_json;
    s_live_layout_json = layout_json;
}

void tracker_clear_live_template_override(void) {
    if (s_live_template_json) {
        cJSON_Delete(s_live_template_json);
        s_live_template_json = nullptr;
    }
    if (s_live_lang_json) {
        cJSON_Delete(s_live_lang_json);
        s_live_lang_json = nullptr;
    }
    if (s_live_layout_json) {
        cJSON_Delete(s_live_layout_json);
        s_live_layout_json = nullptr;
    }
}

bool tracker_has_live_template_override(void) {
    return s_live_template_json != nullptr;
}

// Two linked-goal identities refer to the same goal when type, root, parent, and stage all match.
static bool visual_link_same(const CounterLinkedGoal &a, const CounterLinkedGoal &b) {
    return a.type == b.type &&
           strcmp(a.root_name, b.root_name) == 0 &&
           strcmp(a.parent_root, b.parent_root) == 0 &&
           strcmp(a.stage_id, b.stage_id) == 0;
}

// Search-linked sets: items that should remain visible because a matching counter/header links to them
static std::unordered_set<std::string> s_linked_top; // Top-level items (root_name, no parent_root)
static std::unordered_set<std::string> s_linked_sub; // Sub-items: composite key "parent_root\troot_name"


// --------- GOAL DESCRIPTIONS ---------

// Optional per-goal explanations, shown as a tooltip while the cursor is over that goal on the map.
// Deliberately kept here instead of on TrackableCategory/TrackableItem: serialize_template_data()
// memcpys those structs into the shared buffer on every push to the overlay, so an inline field
// would cost hundreds of kilobytes per push on a large template for text the overlay never shows.
// Only the descriptions that actually exist take up any room here.
//
// Keyed by a type tag plus the goal's root name, plus the stage ID for a multi-stage goal's stage,
// because a root name is only unique within its own goal type. Tabs separate the parts; a root name
// can never contain one.
static std::unordered_map<std::string, std::string> s_goal_descriptions;

// Maximum width of a description tooltip, as a multiple of the UI font size. Wide enough to read
// comfortably, narrow enough that a long description wraps into a block instead of one line running
// the width of the screen.
static constexpr float TRACKER_DESCRIPTION_WRAP_EM = 24.0f;

// Builds one description lookup key. The same function serves the load side and the hover side, so
// the two can never disagree about where a description lives.
static void tracker_description_key(char *out, size_t out_size, char type_tag,
                                    const char *root_name, const char *stage_id) {
    if (stage_id && stage_id[0] != '\0') {
        snprintf(out, out_size, "%c\t%s\t%s", type_tag, root_name ? root_name : "", stage_id);
    } else {
        snprintf(out, out_size, "%c\t%s", type_tag, root_name ? root_name : "");
    }
}

// Files a goal's description, if the language file has one, under the key the map will ask for. The
// language key is whatever the goal's display name was read from plus ".desc", which is exactly
// what the template editor writes.
static void tracker_store_goal_description(cJSON *lang_json, const char *lang_key, char type_tag,
                                           const char *root_name, const char *stage_id) {
    if (!lang_json || !lang_key) return;

    char desc_lang_key[576];
    snprintf(desc_lang_key, sizeof(desc_lang_key), "%s.desc", lang_key);
    cJSON *entry = cJSON_GetObjectItem(lang_json, desc_lang_key);
    if (!cJSON_IsString(entry) || !entry->valuestring || entry->valuestring[0] == '\0') return;

    char key[448];
    tracker_description_key(key, sizeof(key), type_tag, root_name, stage_id);
    s_goal_descriptions[key] = entry->valuestring;
}

// Dotted form of an advancement root name, the shape its language keys use: "minecraft:story/root"
// becomes "minecraft.story.root". Mirrors what the parser does when it reads display names.
static void tracker_advancement_lang_root(char *out, size_t out_size, const char *root_name) {
    strncpy(out, root_name ? root_name : "", out_size - 1);
    out[out_size - 1] = '\0';
    for (char *p = out; *p; p++) {
        if (*p == ':' || *p == '/') *p = '.';
    }
}

// Rebuilds the description lookup for a freshly parsed template. Walking the goals rather than the
// language file drops descriptions left behind by goals that no longer exist, and puts every entry
// under a key the map can actually ask for. Runs once per template load, never per frame.
//
// Criteria and sub-stats are skipped: descriptions are a main-goal feature, and a tooltip on every
// little sub-icon would fire constantly while the cursor crosses the map.
static void tracker_build_goal_descriptions(const TemplateData *td, cJSON *lang_json) {
    s_goal_descriptions.clear();
    if (!td || !lang_json) return;

    char lang_key[512];

    for (int i = 0; i < td->advancement_count; i++) {
        const TrackableCategory *cat = td->advancements ? td->advancements[i] : nullptr;
        if (!cat) continue;
        char dotted_root[256];
        tracker_advancement_lang_root(dotted_root, sizeof(dotted_root), cat->root_name);
        snprintf(lang_key, sizeof(lang_key), "advancement.%s", dotted_root);
        tracker_store_goal_description(lang_json, lang_key, 'a', cat->root_name, nullptr);
    }

    for (int i = 0; i < td->stat_count; i++) {
        const TrackableCategory *cat = td->stats ? td->stats[i] : nullptr;
        if (!cat) continue;
        snprintf(lang_key, sizeof(lang_key), "stat.%s", cat->root_name);
        tracker_store_goal_description(lang_json, lang_key, 's', cat->root_name, nullptr);
    }

    for (int i = 0; i < td->unlock_count; i++) {
        const TrackableItem *item = td->unlocks ? td->unlocks[i] : nullptr;
        if (!item) continue;
        snprintf(lang_key, sizeof(lang_key), "unlock.%s", item->root_name);
        tracker_store_goal_description(lang_json, lang_key, 'u', item->root_name, nullptr);
    }

    for (int i = 0; i < td->custom_goal_count; i++) {
        const TrackableItem *item = td->custom_goals ? td->custom_goals[i] : nullptr;
        if (!item) continue;
        snprintf(lang_key, sizeof(lang_key), "custom.%s", item->root_name);
        tracker_store_goal_description(lang_json, lang_key, 'c', item->root_name, nullptr);
    }

    for (int i = 0; i < td->counter_goal_count; i++) {
        const CounterGoal *goal = td->counter_goals ? td->counter_goals[i] : nullptr;
        if (!goal) continue;
        snprintf(lang_key, sizeof(lang_key), "counter.%s", goal->root_name);
        tracker_store_goal_description(lang_json, lang_key, 'n', goal->root_name, nullptr);
    }

    // Multi-stage goals carry a description of their own plus one per stage. The parent's display
    // name key already ends in ".display_name", so its description sits on a sibling key instead.
    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        const MultiStageGoal *goal = td->multi_stage_goals ? td->multi_stage_goals[i] : nullptr;
        if (!goal) continue;
        snprintf(lang_key, sizeof(lang_key), "multi_stage_goal.%s", goal->root_name);
        tracker_store_goal_description(lang_json, lang_key, 'm', goal->root_name, nullptr);

        for (int j = 0; j < goal->stage_count; j++) {
            const SubGoal *stage = goal->stages ? goal->stages[j] : nullptr;
            if (!stage) continue;
            snprintf(lang_key, sizeof(lang_key), "multi_stage_goal.%s.stage.%s",
                     goal->root_name, stage->stage_id);
            tracker_store_goal_description(lang_json, lang_key, 'm', goal->root_name, stage->stage_id);
        }
    }

    // Text headers, keyed by decoration ID. Lines and arrows carry no text and so no description.
    for (int i = 0; i < td->decoration_count; i++) {
        const DecorationElement *deco = td->decorations ? td->decorations[i] : nullptr;
        if (!deco || deco->type != DECORATION_TEXT_HEADER) continue;
        snprintf(lang_key, sizeof(lang_key), "decoration.%s", deco->id);
        tracker_store_goal_description(lang_json, lang_key, 'd', deco->id, nullptr);
    }

    if (!s_goal_descriptions.empty()) {
        log_message(LOG_INFO, "[TRACKER] Loaded %d goal description(s).\n", (int) s_goal_descriptions.size());
    }
}

// Reads every "<lang key>.overlay" text into one pool owned by the template and points the goals at
// it. A missing or empty entry leaves the goal on its display name. The overlay process gets the
// pool appended to the shared buffer and rebases the pointers onto its own copy.
static void tracker_build_overlay_names(TemplateData *td, cJSON *lang_json) {
    if (!td) return;
    free(td->overlay_name_pool);
    td->overlay_name_pool = nullptr;
    td->overlay_name_pool_size = 0;
    if (!lang_json) return;

    std::vector<std::pair<const char **, std::string> > found;
    char overlay_key[640];
    auto read = [&](const char *lang_key, const char **target) {
        *target = nullptr;
        snprintf(overlay_key, sizeof(overlay_key), "%s.overlay", lang_key);
        cJSON *entry = cJSON_GetObjectItem(lang_json, overlay_key);
        if (cJSON_IsString(entry) && entry->valuestring && entry->valuestring[0] != '\0')
            found.emplace_back(target, entry->valuestring);
    };

    char lang_key[512];
    char crit_key[576];
    auto read_category = [&](TrackableCategory *cat) {
        read(lang_key, &cat->overlay_name);
        for (int j = 0; j < cat->criteria_count; j++) {
            TrackableItem *crit = cat->criteria ? cat->criteria[j] : nullptr;
            if (!crit) continue;
            snprintf(crit_key, sizeof(crit_key), "%s.criteria.%s", lang_key, crit->root_name);
            read(crit_key, &crit->overlay_name);
        }
    };
    for (int i = 0; i < td->advancement_count; i++) {
        TrackableCategory *cat = td->advancements ? td->advancements[i] : nullptr;
        if (!cat) continue;
        char dotted_root[256];
        tracker_advancement_lang_root(dotted_root, sizeof(dotted_root), cat->root_name);
        snprintf(lang_key, sizeof(lang_key), "advancement.%s", dotted_root);
        read_category(cat);
    }
    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *cat = td->stats ? td->stats[i] : nullptr;
        if (!cat) continue;
        snprintf(lang_key, sizeof(lang_key), "stat.%s", cat->root_name);
        read_category(cat);
    }
    for (int i = 0; i < td->unlock_count; i++) {
        TrackableItem *item = td->unlocks ? td->unlocks[i] : nullptr;
        if (!item) continue;
        snprintf(lang_key, sizeof(lang_key), "unlock.%s", item->root_name);
        read(lang_key, &item->overlay_name);
    }
    for (int i = 0; i < td->custom_goal_count; i++) {
        TrackableItem *item = td->custom_goals ? td->custom_goals[i] : nullptr;
        if (!item) continue;
        snprintf(lang_key, sizeof(lang_key), "custom.%s", item->root_name);
        read(lang_key, &item->overlay_name);
    }
    for (int i = 0; i < td->counter_goal_count; i++) {
        CounterGoal *goal = td->counter_goals ? td->counter_goals[i] : nullptr;
        if (!goal) continue;
        snprintf(lang_key, sizeof(lang_key), "counter.%s", goal->root_name);
        read(lang_key, &goal->overlay_name);
    }
    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        MultiStageGoal *goal = td->multi_stage_goals ? td->multi_stage_goals[i] : nullptr;
        if (!goal) continue;
        snprintf(lang_key, sizeof(lang_key), "multi_stage_goal.%s", goal->root_name);
        read(lang_key, &goal->overlay_name);
        for (int j = 0; j < goal->stage_count; j++) {
            SubGoal *stage = goal->stages ? goal->stages[j] : nullptr;
            if (!stage) continue;
            snprintf(lang_key, sizeof(lang_key), "multi_stage_goal.%s.stage.%s", goal->root_name, stage->stage_id);
            read(lang_key, &stage->overlay_name);
        }
    }
    if (found.empty()) return;

    size_t total = 0;
    for (const auto &f: found) total += f.second.size() + 1;
    td->overlay_name_pool = (char *) malloc(total);
    if (!td->overlay_name_pool) {
        for (const auto &f: found) *f.first = nullptr;
        return;
    }
    td->overlay_name_pool_size = total;
    size_t at = 0;
    for (const auto &f: found) {
        memcpy(td->overlay_name_pool + at, f.second.c_str(), f.second.size() + 1);
        *f.first = td->overlay_name_pool + at;
        at += f.second.size() + 1;
    }
    log_message(LOG_INFO, "[TRACKER] Loaded %d overlay name(s).\n", (int) found.size());
}

// Whether a description tooltip is allowed right now and the cursor is over this goal. The empty
// check comes first so a template without a single description costs nothing at all per goal.
static bool tracker_description_hover_ok(const Tracker *t, const ImVec2 &rect_min, const ImVec2 &rect_max) {
    if (s_goal_descriptions.empty()) return false;
    // The Visual Layout Editor is for placing goals, and a tooltip trailing the cursor there would
    // cover the very goals being dragged.
    if (!t || t->is_visual_layout_editing) return false;
    // Another window sits over the map under the cursor, so the goal is not really being hovered.
    if (t->map_interactions_blocked) return false;
    return ImGui::IsMouseHoveringRect(rect_min, rect_max);
}

// The description filed under this key, or nullptr when the goal has none.
static const std::string *tracker_find_description(char type_tag, const char *root_name, const char *stage_id) {
    char key[448];
    tracker_description_key(key, sizeof(key), type_tag, root_name, stage_id);
    auto it = s_goal_descriptions.find(key);
    return (it == s_goal_descriptions.end()) ? nullptr : &it->second;
}

// Matches the search term against the description filed under this key: its text, or the "desc"
// keyword for any goal that has one. The empty checks come first so a template without descriptions,
// or an empty search box, never builds a key.
static bool tracker_description_matches_search(char type_tag, const char *root_name, const char *stage_id,
                                               const char *search) {
    if (s_goal_descriptions.empty() || !search || search[0] == '\0') return false;
    const std::string *description = tracker_find_description(type_tag, root_name, stage_id);
    if (!description) return false;
    if (strcasecmp(search, "desc") == 0) return true;
    return str_contains_insensitive(description->c_str(), search);
}

static void tracker_draw_description_tooltip(const std::string &description) {
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * TRACKER_DESCRIPTION_WRAP_EM);
    ImGui::TextUnformatted(description.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

// Shows a goal's description while the cursor is over the given rectangle. The lookup only runs
// once the hover test has passed, so nothing but the one goal under the cursor is ever touched.
//
// Called before the goal's checkbox is drawn, on purpose. A checkbox sets its own, more specific
// tooltip and ImGui keeps whichever was set last, so on the small area where the two overlap the
// checkbox wins without either site needing to know about the other.
static void tracker_show_goal_description(const Tracker *t, const ImVec2 &rect_min, const ImVec2 &rect_max,
                                          char type_tag, const char *root_name) {
    if (!tracker_description_hover_ok(t, rect_min, rect_max)) return;
    const std::string *description = tracker_find_description(type_tag, root_name, nullptr);
    if (description) tracker_draw_description_tooltip(*description);
}

// A multi-stage goal shows the description of the stage it is currently on, falling back to the
// goal's own when that stage has none. current_stage is whatever the active view already computed,
// so the coop Per-Player view shows each player's own stage without this knowing about coop at all.
static void tracker_show_multi_stage_description(const Tracker *t, const ImVec2 &rect_min, const ImVec2 &rect_max,
                                                 const MultiStageGoal *goal) {
    if (!goal || !tracker_description_hover_ok(t, rect_min, rect_max)) return;

    const char *stage_id = nullptr;
    if (goal->stages && goal->current_stage >= 0 && goal->current_stage < goal->stage_count &&
        goal->stages[goal->current_stage]) {
        stage_id = goal->stages[goal->current_stage]->stage_id;
    }

    const std::string *description = tracker_find_description('m', goal->root_name, stage_id);
    if (!description && stage_id) description = tracker_find_description('m', goal->root_name, nullptr);
    if (description) tracker_draw_description_tooltip(*description);
}

// Mirrors the colored status tags shown in the template editor (Hidden, Row 1/2/3, recipe,
// multi-stat, hidden sub-stats, manual position). The search term must exactly equal a recognized
// keyword for the matching flag to count, so typing e.g. "hidden" or "pos" filters the list down to
// flagged goals without polluting ordinary name/root searches. effective_row is the overlay row the
// goal actually lands on (1, 2 or 3), so "r2"/"r3" reveal goals that sit there by default, not just
// the ones forced there; pass 0 to disable row matching. is_multi_stat / substats_hidden_in_row1
// only apply to stat categories, is_complex only to advancements/achievements/recipes with criteria.
// Pass false for flags a goal type lacks.
static bool indicator_matches_search(const char *search, bool is_hidden, int effective_row,
                                     bool is_recipe, bool manual_pos_set,
                                     bool is_multi_stat = false,
                                     bool substats_hidden_in_row1 = false,
                                     bool is_complex = false,
                                     bool is_post_run = false) {
    if (!search || search[0] == '\0') return false;
    if (is_post_run && (strcasecmp(search, "post") == 0 || strcasecmp(search, "postrun") == 0
                        || strcasecmp(search, "post-run") == 0))
        return true;
    if (is_hidden && strcasecmp(search, "hidden") == 0) return true;
    if (is_complex && (strcasecmp(search, "complex") == 0 || strcasecmp(search, "cmplx") == 0)) return true;
    if (effective_row == 1 && (strcasecmp(search, "row1") == 0 || strcasecmp(search, "r1") == 0)) return true;
    if (effective_row == 2 && (strcasecmp(search, "row2") == 0 || strcasecmp(search, "r2") == 0)) return true;
    if (effective_row == 3 && (strcasecmp(search, "row3") == 0 || strcasecmp(search, "r3") == 0)) return true;
    if (is_recipe && (strcasecmp(search, "recipe") == 0 || strcasecmp(search, "rcp") == 0)) return true;
    if (is_multi_stat && (strcasecmp(search, "multi") == 0 || strcasecmp(search, "multistat") == 0
                          || strcasecmp(search, "multi-stat") == 0))
        return true;
    if (substats_hidden_in_row1 && (strcasecmp(search, "nor1") == 0 || strcasecmp(search, "no-r1") == 0
                                    || strcasecmp(search, "norow1") == 0))
        return true;
    if (manual_pos_set && (strcasecmp(search, "pos") == 0 || strcasecmp(search, "position") == 0
                           || strcasecmp(search, "manual") == 0))
        return true;
    return false;
}

// The "calc" tag: matches a Calculated Stat (one whose value comes from a formula).
static bool calc_keyword_matches(const TrackableItem *item, const char *search) {
    return item && item->calc && search &&
           (strcasecmp(search, "calc") == 0 || strcasecmp(search, "calculated") == 0);
}

// Effective overlay row of a top-level category: advancements/achievements/recipes default to
// Row 2 (forced to Row 3 via in_3rd_row); stats default to Row 3 (forced to Row 2 via in_2nd_row).
static int category_effective_row(const TrackableCategory *cat, bool is_stat_section) {
    if (is_stat_section) return cat->in_2nd_row ? 2 : 3;
    return cat->in_3rd_row ? 3 : 2;
}

// Effective overlay row of a category's sub-items (advancement criteria and multi-stat sub-stats):
// Row 1, or 0 (no row) when they never reach it. A simple stat's auto-generated criterion is never
// on Row 1, and a multi-stat can opt its sub-stats out via hide_substats_in_row1, so "r1"/"row1"
// must not turn either of them up.
static int subitem_effective_row(const TrackableCategory *cat) {
    if (cat->is_single_stat_category || cat->hide_substats_in_row1) return 0;
    return 1;
}

// Text-only category match (no indicator keywords). Feeds category_reveals_children() below.
static bool category_text_matches_search(const TrackableCategory *cat, const char *search) {
    return str_contains_insensitive(cat->display_name, search)
           || str_contains_insensitive(cat->root_name, search)
           || str_contains_insensitive(cat->icon_path, search);
}

// True when the search is one of the multi-stat keywords ("multi", "nor1", ...) and this category
// answers to it. Every other flag is passed as unset so only those two can match here, which keeps
// the keyword aliases defined in exactly one place.
static bool category_substat_keyword_matches(const TrackableCategory *cat, const char *search,
                                             bool is_stat_section) {
    if (!is_stat_section || cat->is_single_stat_category) return false;
    return indicator_matches_search(search, false, 0, false, false, true, cat->hide_substats_in_row1);
}

// Complex advancements/achievements/recipes: a non-stat category with criteria. Achievements only
// gained criteria in 1.7.2, so older versions never answer to the keyword.
static bool category_is_complex(const TrackableCategory *cat, bool is_stat_section, MC_Version version) {
    return !is_stat_section && version >= MC_VERSION_1_7_2 && cat->criteria_count > 0;
}

// True when the search is one of the complex keywords ("complex", "cmplx") and this category is a
// complex advancement. Every other flag is passed as unset so only that one can match here.
static bool category_complex_keyword_matches(const TrackableCategory *cat, const char *search,
                                             bool is_stat_section, MC_Version version) {
    if (!category_is_complex(cat, is_stat_section, version)) return false;
    return indicator_matches_search(search, false, 0, false, false, false, false, true);
}

// Whether a search should reveal a parent's whole child list. A genuine name/id/icon match does,
// and so do the multi-stat and complex keywords, since those describe the sub-items themselves.
// Other indicator matches (e.g. "r2") keep the category atomic so its Row 1 criteria stay hidden.
static bool category_reveals_children(const TrackableCategory *cat, const char *search,
                                      bool is_stat_section, MC_Version version) {
    return category_text_matches_search(cat, search)
           || category_substat_keyword_matches(cat, search, is_stat_section)
           || category_complex_keyword_matches(cat, search, is_stat_section, version)
           || (cat->is_post_run &&
               indicator_matches_search(search, false, 0, false, false, false, false, false, true));
}

// Search helpers: match display_name, root_name, and icon_path against the search buffer.
// effective_row is the overlay row this item lands on (criteria/sub-stats are always Row 1).
// description_tag is the item's description type tag ('u' unlocks, 'c' custom goals), or 0 for
// criteria and sub-stats, which never carry a description.
static bool item_matches_search(const TrackableItem *item, const char *search, int effective_row,
                                char description_tag = 0) {
    return str_contains_insensitive(item->display_name, search)
           || str_contains_insensitive(item->root_name, search)
           || str_contains_insensitive(item->icon_path, search)
           || str_contains_insensitive(item->group, search)
           || (description_tag && tracker_description_matches_search(description_tag, item->root_name, nullptr,
                                                                      search))
           || calc_keyword_matches(item, search)
           || indicator_matches_search(search, item->is_hidden, effective_row, false,
                                       item->icon_pos.is_set || item->text_pos.is_set ||
                                       item->progress_pos.is_set);
}

static bool category_matches_search(const TrackableCategory *cat, const char *search, bool is_stat_section,
                                    MC_Version version) {
    // Only stat categories can be multi-stats, so the advancement section never matches those two.
    const bool is_multi_stat = is_stat_section && !cat->is_single_stat_category;
    return category_text_matches_search(cat, search)
           || tracker_description_matches_search(is_stat_section ? 's' : 'a', cat->root_name, nullptr, search)
           || indicator_matches_search(search, cat->is_hidden, category_effective_row(cat, is_stat_section),
                                       cat->is_recipe,
                                       cat->icon_pos.is_set || cat->text_pos.is_set ||
                                       cat->progress_pos.is_set,
                                       is_multi_stat,
                                       is_multi_stat && cat->hide_substats_in_row1,
                                       category_is_complex(cat, is_stat_section, version),
                                       cat->is_post_run)
           || (is_stat_section && cat->is_single_stat_category && cat->criteria_count > 0 &&
               calc_keyword_matches(cat->criteria[0], search));
}

// Text-only counter match (no indicator keywords). Used for link expansion so that an indicator
// search like "r3" reveals the matching counter itself without dragging in its linked goals.
static bool counter_text_matches_search(const CounterGoal *goal, const char *search) {
    return str_contains_insensitive(goal->display_name, search)
           || str_contains_insensitive(goal->root_name, search)
           || str_contains_insensitive(goal->icon_path, search);
}

static bool counter_matches_search(const CounterGoal *goal, const char *search) {
    return counter_text_matches_search(goal, search)
           || tracker_description_matches_search('n', goal->root_name, nullptr, search)
           || indicator_matches_search(search, goal->is_hidden, goal->in_2nd_row ? 2 : 3, false,
                                       goal->icon_pos.is_set || goal->text_pos.is_set ||
                                       goal->progress_pos.is_set);
}

static bool ms_goal_matches_search(const MultiStageGoal *goal, const char *search) {
    return str_contains_insensitive(goal->display_name, search)
           || str_contains_insensitive(goal->root_name, search)
           || str_contains_insensitive(goal->icon_path, search)
           || tracker_description_matches_search('m', goal->root_name, nullptr, search)
           || indicator_matches_search(search, goal->is_hidden, goal->in_2nd_row ? 2 : 3, false,
                                       goal->icon_pos.is_set || goal->text_pos.is_set ||
                                       goal->progress_pos.is_set);
}

// For multi-stage goals: match the active stage's display_text, stage_id, description, and icon_path
// (only if stage icons are in use)
static bool stage_matches_search(const MultiStageGoal *goal, const SubGoal *stage, const char *search) {
    return str_contains_insensitive(stage->display_text, search)
           || (goal->stages && goal->current_stage >= 0 && goal->current_stage < goal->stage_count &&
               goal->stages[goal->current_stage] == stage &&
               str_contains_insensitive(ms_stage_shown_text(goal, goal->current_stage), search))
           || str_contains_insensitive(stage->stage_id, search)
           || tracker_description_matches_search('m', goal->root_name, stage->stage_id, search)
           || (goal->use_stage_icons && str_contains_insensitive(stage->icon_path, search));
}


// Simple string hashing function (djb2) to create a safe filename from a world path
static unsigned long hash_string(const char *str) {
    unsigned long hash = 5381;
    int c;
    while ((c = *str++))
        hash = ((hash << 5) + hash) + c; /* hash * 33 + c */
    return hash;
}

// Manages the per-world notes manifest and determines the correct notes file path
static void tracker_update_notes_path(Tracker *t, const AppSettings *settings) {
    if (settings->per_world_notes) {
        // Per World Mode
        if (t->world_name[0] == '\0' || t->saves_path[0] == '\0') {
            t->notes_path[0] = '\0';
            return;
        }

        // Create a unique identifier for the world
        char full_world_path[MAX_PATH_LENGTH * 2];
        snprintf(full_world_path, sizeof(full_world_path), "%s/%s", t->saves_path, t->world_name);

        // Hash the full path
        unsigned long world_hash = hash_string(full_world_path);
        snprintf(t->notes_path, MAX_PATH_LENGTH, "%s/%lu.txt", get_notes_dir_path(), world_hash);

        // Manifest Management
        fs_ensure_directory_exists(get_notes_dir_path());
        cJSON *manifest = cJSON_from_file(get_notes_manifest_path());
        if (!manifest) manifest = cJSON_CreateArray();

        cJSON *entry_to_update = nullptr;
        cJSON *entry = nullptr;
        cJSON_ArrayForEach(entry, manifest) {
            cJSON *hash_item = cJSON_GetObjectItem(entry, "hash");
            if (cJSON_IsNumber(hash_item) && (unsigned long) hash_item->valuedouble == world_hash) {
                entry_to_update = entry;
                break;
            }
        }

        bool save_needed = false; // Default to FALSE to prevent loops
        double current_time = (double) time(0);

        if (entry_to_update) {
            // World exists. Check timestamp before writing!
            cJSON *last_used_item = cJSON_GetObjectItem(entry_to_update, "last_used");
            double last_time = cJSON_IsNumber(last_used_item) ? last_used_item->valuedouble : 0;

            // Only write if more than 5 seconds have passed.
            if ((current_time - last_time) > 5.0) {
                cJSON_ReplaceItemInObject(entry_to_update, "last_used", cJSON_CreateNumber(current_time));
                save_needed = true;
            }
        } else {
            // New world, add a new entry (Always save new entries)
            cJSON *new_entry = cJSON_CreateObject();
            cJSON_AddNumberToObject(new_entry, "hash", (double) world_hash);
            cJSON_AddStringToObject(new_entry, "path", full_world_path);
            cJSON_AddNumberToObject(new_entry, "last_used", (double) time(0));
            cJSON_AddItemToArray(manifest, new_entry);
            save_needed = true;

            // Check if we need to prune old notes (LRU)
            if (cJSON_GetArraySize(manifest) > MAX_WORLD_NOTES) {
                cJSON *oldest_entry = nullptr;
                double oldest_time = -1;
                int oldest_index = -1;

                int current_index = 0;
                cJSON_ArrayForEach(entry, manifest) {
                    double last_used = cJSON_GetObjectItem(entry, "last_used")->valuedouble;
                    if (oldest_time == -1 || last_used < oldest_time) {
                        oldest_time = last_used;
                        oldest_entry = entry;
                        oldest_index = current_index;
                    }
                    current_index++;
                }

                if (oldest_entry && oldest_index != -1) {
                    unsigned long hash_to_delete = (unsigned long) cJSON_GetObjectItem(oldest_entry, "hash")->
                            valuedouble;
                    char path_to_delete[MAX_PATH_LENGTH];
                    snprintf(path_to_delete, sizeof(path_to_delete), "%s/%lu.txt", get_notes_dir_path(),
                             hash_to_delete);
                    if (remove(path_to_delete) == 0) {
                        log_message(LOG_INFO, "[NOTES] Pruned old notes file: %s\n", path_to_delete);
                    }
                    cJSON_DeleteItemFromArray(manifest, oldest_index);
                }
            }
        }

        // Save the updated manifest ONLY if necessary
        if (save_needed) {
            FILE *manifest_file = fopen(get_notes_manifest_path(), "w");
            if (manifest_file) {
                char *manifest_str = cJSON_Print(manifest);
                fputs(manifest_str, manifest_file);
                fclose(manifest_file);
                free(manifest_str);
            }
        }
        cJSON_Delete(manifest);
    } else {
        // Per template mode
        construct_template_paths((AppSettings *) settings);
        strncpy(t->notes_path, settings->notes_path, MAX_PATH_LENGTH - 1);
        t->notes_path[MAX_PATH_LENGTH - 1] = '\0';
    }
}


// NON STATIC FUNCTION -------------------------------------------------------------------

bool str_contains_insensitive(const char *haystack, const char *needle) {
    if (!needle || *needle == '\0') return true;
    if (!haystack) return false;

    // Optimized: No memory allocation
    const char *h = haystack;
    const char *n_start = needle;

    while (*h) {
        const char *h_iter = h;
        const char *n_iter = n_start;

        while (*h_iter && *n_iter &&
               (tolower((unsigned char) *h_iter) == tolower((unsigned char) *n_iter))) {
            h_iter++;
            n_iter++;
        }

        if (*n_iter == '\0') return true; // Found match
        h++;
    }
    return false;
}

// END OF NON STATIC FUNCTION -------------------------------------------------------------------

// Builds s_linked_top and s_linked_sub from counters and text headers that match the current search.
// One layer deep only (no transitivity). Exact matching (no parent/child propagation).
static void build_search_linked_sets(const Tracker *t) {
    PROFILE_SCOPE("build_search_linked_sets");
    s_linked_top.clear();
    s_linked_sub.clear();
    if (t->search_buffer[0] == '\0') return;

    const TemplateData *td = t->template_data;
    if (!td) return;

    auto add_linked = [td](const CounterLinkedGoal *goals, int count) {
        for (int j = 0; j < count; j++) {
            // If a specific multi-stage goal stage is linked, only show it when that stage is active
            if (goals[j].stage_id[0] != '\0') {
                bool stage_active = false;
                for (int k = 0; k < td->multi_stage_goal_count; k++) {
                    MultiStageGoal *msg = td->multi_stage_goals[k];
                    if (!msg || strcmp(msg->root_name, goals[j].root_name) != 0) continue;
                    SubGoal *active = msg->stages[msg->current_stage];
                    if (active && strcmp(active->stage_id, goals[j].stage_id) == 0) {
                        stage_active = true;
                    }
                    break;
                }
                if (!stage_active) continue; // Skip - linked stage is not the current one
            }

            if (goals[j].parent_root[0] != '\0') {
                std::string key = std::string(goals[j].parent_root) + "\t" + goals[j].root_name;
                s_linked_sub.insert(key);
            } else {
                s_linked_top.insert(goals[j].root_name);
            }
        }
    };

    // Counters: if counter matches search (by text, not an indicator keyword), add its linked goals
    for (int i = 0; i < td->counter_goal_count; i++) {
        CounterGoal *counter = td->counter_goals[i];
        if (counter_text_matches_search(counter, t->search_buffer)) {
            add_linked(counter->linked_goals, counter->linked_goal_count);
        }
    }

    // Text headers: if header matches search, add its linked items (no transitivity)
    for (int i = 0; i < td->decoration_count; i++) {
        DecorationElement *deco = td->decorations[i];
        if (deco->type != DECORATION_TEXT_HEADER) continue;
        if (str_contains_insensitive(deco->display_text, t->search_buffer) ||
            str_contains_insensitive(deco->id, t->search_buffer)) {
            add_linked(deco->linked_goals, deco->linked_goal_count);
        }
    }
}


/**
 * @brief Loads a GIF, converting its frames into an AnimatedTexture struct.
 * If the GIF has no frame timing information, a default delay is applied to each frame.
 * If the GIF isn't square-shaped, it is scaled to be square, that it renders properly.
 * @param renderer The SDL_Renderer to create textures with.
 * @param path The path to the .gif file.
 * @param scale_mode The SDL_ScaleMode to use when scaling the frames.
 * @return A pointer to a newly allocated AnimatedTexture, or nullptr on failure.
 */
static AnimatedTexture *load_animated_gif(SDL_Renderer *renderer, const char *path, SDL_ScaleMode scale_mode) {
    IMG_Animation *anim = IMG_LoadAnimation(path);
    if (!anim) {
        log_message(LOG_ERROR, "[TRACKER - GIF LOAD] Failed to load animation %s: %s\n", path, SDL_GetError());
        return nullptr;
    }

    AnimatedTexture *anim_texture = (AnimatedTexture *) calloc(1, sizeof(AnimatedTexture));
    if (!anim_texture) {
        IMG_FreeAnimation(anim);
        return nullptr;
    }

    anim_texture->frame_count = anim->count;
    anim_texture->frames = (SDL_Texture **) calloc(anim->count, sizeof(SDL_Texture *));
    anim_texture->delays = (int *) calloc(anim->count, sizeof(int));

    if (!anim_texture->frames || !anim_texture->delays) {
        // Allocation failed
        free(anim_texture->frames);
        anim_texture->frames = nullptr;
        free(anim_texture->delays);
        anim_texture->delays = nullptr;
        free(anim_texture);
        anim_texture = nullptr;
        IMG_FreeAnimation(anim);
        return nullptr;
    }

    Uint32 total_duration = 0;
    for (int i = 0; i < anim->count; i++) {
        SDL_Surface *frame_surface = anim->frames[i];
        SDL_Texture *final_frame_texture = nullptr;

        const int w = frame_surface->w;
        const int h = frame_surface->h;

        // If the frame is not square, use the renderer to create a new padded square texture.
        if (w != h) {
            const int side = (w > h) ? w : h;

            // 1. Create a temporary texture from the original non-square surface.
            SDL_Texture *temp_texture = SDL_CreateTextureFromSurface(renderer, frame_surface);
            if (!temp_texture) {
                SDL_Log("Failed to create temporary texture from GIF frame: %s", SDL_GetError());
                log_message(LOG_ERROR, "Failed to create temporary texture from GIF frame: %s", SDL_GetError());
                anim_texture->frames[i] = nullptr; // Mark as failed
                continue; // Skip to next frame
            }

            // 2. Create the new, blank square texture. It must be a "render target".
            final_frame_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET, side,
                                                    side);
            if (final_frame_texture) {
                // Make the texture support transparency
                SDL_SetTextureBlendMode(final_frame_texture, SDL_BLENDMODE_BLEND);

                // 3. Set the renderer to draw onto our new texture instead of the window.
                SDL_SetRenderTarget(renderer, final_frame_texture);

                // 4. Clear the new texture with a fully transparent color.
                SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0);
                SDL_RenderClear(renderer);

                // 5. Define where the original image will be drawn on the new texture.
                SDL_FRect dest_rect = {(float) (side - w) / 2.0f, (float) (side - h) / 2.0f, (float) w, (float) h};

                // 6. Render the temporary texture onto our new square texture.
                SDL_RenderTexture(renderer, temp_texture, nullptr, &dest_rect);

                // 7. Reset the renderer to draw back to the window.
                SDL_SetRenderTarget(renderer, nullptr);
            }

            // 8. Clean up the temporary texture.
            SDL_DestroyTexture(temp_texture);
        } else {
            // If the frame was already square, just create the texture directly.
            // Convert to a standard format first for robustness.
            SDL_Surface *formatted_surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
            if (formatted_surface) {
                SDL_BlitSurface(frame_surface, nullptr, formatted_surface, nullptr);
                final_frame_texture = SDL_CreateTextureFromSurface(renderer, formatted_surface);
                SDL_DestroySurface(formatted_surface);
            } else {
                final_frame_texture = SDL_CreateTextureFromSurface(renderer, frame_surface);
            }
        }

        anim_texture->frames[i] = final_frame_texture;

        if (!anim_texture->frames[i]) {
            log_message(LOG_ERROR, "[TRACKER - GIF LOAD] Failed to create texture for frame %d from %s\n", i, path);
            // Cleanup if a frame texture fails to create
            free(anim_texture->frames);
            anim_texture->frames = nullptr;
            free(anim_texture->delays);
            anim_texture->delays = nullptr;
            free(anim_texture);
            anim_texture = nullptr;
            IMG_FreeAnimation(anim);
            return nullptr;
        }

        SDL_SetTextureBlendMode(anim_texture->frames[i], SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(anim_texture->frames[i], scale_mode);
        anim_texture->delays[i] = anim->delays[i];
        total_duration += anim->delays[i];
    }
    anim_texture->total_duration = total_duration;

    // If the GIF has no timing info, calculate a default animation speed
    if (anim_texture->total_duration == 0 && anim_texture->frame_count > 0) {
        log_message(LOG_INFO, "[TRACKER - GIF LOAD] GIF at '%s' has no timing info. Applying default %dms delay.\n",
                    path,
                    DEFAULT_GIF_DELAY_MS);
        total_duration = 0; // Reset to recalculate
        for (int i = 0; i < anim_texture->frame_count; i++) {
            anim_texture->delays[i] = DEFAULT_GIF_DELAY_MS;
            total_duration += DEFAULT_GIF_DELAY_MS;
        }
        anim_texture->total_duration = total_duration;
    }

    IMG_FreeAnimation(anim);
    return anim_texture;
}

/**
 * @brief Reloads the global background textures based on current settings.
 * Uses the texture cache for efficiency. Handles missing files by attempting defaults.
 * @param t Tracker instance.
 * @param settings Current application settings.
 */
static void tracker_reload_background_textures(Tracker *t, const AppSettings *settings) {
    if (!t || !settings) return;

    log_message(LOG_INFO, "[TRACKER] Reloading background textures...\n");
    char full_path[MAX_PATH_LENGTH];

    // Helper lambda to load one background
    auto load_bg = [&](const char *setting_path, const char *default_path,
                       SDL_Texture **tex_target, AnimatedTexture **anim_target) {
        *tex_target = nullptr;
        *anim_target = nullptr;
        snprintf(full_path, sizeof(full_path), "%s/gui/%s", get_resources_path(), setting_path);

        if (strstr(full_path, ".gif")) {
            *anim_target = get_animated_texture_from_cache(t->renderer, &t->anim_cache, &t->anim_cache_count,
                                                           &t->anim_cache_capacity, full_path, SDL_SCALEMODE_NEAREST);
        } else {
            *tex_target = get_texture_from_cache(t->renderer, &t->texture_cache, &t->texture_cache_count,
                                                 &t->texture_cache_capacity, full_path, SDL_SCALEMODE_NEAREST);
        }

        // Fallback if loading failed
        if (!*tex_target && !*anim_target) {
            log_message(LOG_ERROR, "[TRACKER] Failed to load background: %s. Trying default...\n", setting_path);
            snprintf(full_path, sizeof(full_path), "%s/gui/%s", get_resources_path(), default_path);
            if (!path_exists(full_path)) {
                // Writable copy missing (seeding never ran or failed); use the shipped one.
                snprintf(full_path, sizeof(full_path), "%s/gui/%s", get_application_dir(), default_path);
            }
            if (strstr(full_path, ".gif")) {
                *anim_target = get_animated_texture_from_cache(t->renderer, &t->anim_cache, &t->anim_cache_count,
                                                               &t->anim_cache_capacity, full_path,
                                                               SDL_SCALEMODE_NEAREST);
            } else {
                *tex_target = get_texture_from_cache(t->renderer, &t->texture_cache, &t->texture_cache_count,
                                                     &t->texture_cache_capacity, full_path, SDL_SCALEMODE_NEAREST);
            }
        }
    };

    load_bg(settings->adv_bg_path, DEFAULT_ADV_BG_PATH, &t->adv_bg, &t->adv_bg_anim);
    load_bg(settings->adv_bg_half_done_path, DEFAULT_ADV_BG_HALF_DONE_PATH, &t->adv_bg_half_done,
            &t->adv_bg_half_done_anim);
    load_bg(settings->adv_bg_done_path, DEFAULT_ADV_BG_DONE_PATH, &t->adv_bg_done, &t->adv_bg_done_anim);

    if ((!t->adv_bg && !t->adv_bg_anim) ||
        (!t->adv_bg_half_done && !t->adv_bg_half_done_anim) ||
        (!t->adv_bg_done && !t->adv_bg_done_anim)) {
        log_message(
            LOG_ERROR, "[TRACKER] CRITICAL: Failed to load one or more default background textures during reload.\n");
    }
}


// FOR VERSION-SPECIFIC PARSERS

// -------------------------------------------------------------------
// Per-player legacy baseline snapshots (Era 1: 1.0-1.6.4, no StatsPerWorld).
//
// Stats in this era accumulate across worlds; to report per-world progress we
// snapshot each player's stat values at world load and subtract that baseline
// from live values. Each co-op player has their own baseline persisted to
// {template_base}_{lowercase_username}_snapshot.json so merged progress
// subtracts the correct starting values per player (not the host's for all).
// -------------------------------------------------------------------
struct PlayerLegacySnapshot {
    std::unordered_map<std::string, int> stat_baselines; // stat root_name -> baseline value
    std::unordered_set<std::string> ach_baseline_done; // achievement root_names earned at snapshot
    long long playtime_snapshot = 0; // stat 1100 at snapshot
    std::string snapshot_world_name; // world this baseline belongs to
};

static std::unordered_map<std::string, PlayerLegacySnapshot> *
tracker_legacy_snap_map(Tracker *t) {
    if (!t || !t->legacy_player_snapshots) return nullptr;
    return static_cast<std::unordered_map<std::string, PlayerLegacySnapshot> *>(t->legacy_player_snapshots);
}

static std::string tracker_lower_username(const char *username) {
    std::string s;
    if (!username) return s;
    s.reserve(strlen(username));
    for (const char *p = username; *p != '\0'; p++) {
        unsigned char c = (unsigned char) *p;
        s.push_back((char) ((c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c));
    }
    return s;
}

static void tracker_build_legacy_snapshot_path(const AppSettings *settings, const char *lower_username,
                                               char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!settings) return;
    char base[MAX_PATH_LENGTH];
    construct_template_base_path(settings, base, sizeof(base));
    build_player_snapshot_path(base, lower_username, out, out_size);
}

static void tracker_save_player_snapshot_to_file(const AppSettings *settings,
                                                 const std::string &lower_username,
                                                 const PlayerLegacySnapshot &snap) {
    char path[MAX_PATH_LENGTH];
    tracker_build_legacy_snapshot_path(settings, lower_username.c_str(), path, sizeof(path));
    if (path[0] == '\0') return;

    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    cJSON_AddStringToObject(root, "snapshot_world_name", snap.snapshot_world_name.c_str());
    cJSON_AddNumberToObject(root, "playtime_snapshot", (double) snap.playtime_snapshot);

    cJSON *ach_obj = cJSON_CreateObject();
    for (const auto &name: snap.ach_baseline_done) {
        cJSON_AddBoolToObject(ach_obj, name.c_str(), true);
    }
    cJSON_AddItemToObject(root, "achievements", ach_obj);

    cJSON *stat_obj = cJSON_CreateObject();
    for (const auto &kv: snap.stat_baselines) {
        cJSON_AddNumberToObject(stat_obj, kv.first.c_str(), kv.second);
    }
    cJSON_AddItemToObject(root, "stats", stat_obj);

    FILE *file = fopen(path, "w");
    if (file) {
        char *json_str = cJSON_Print(root);
        if (json_str) {
            fputs(json_str, file);
            free(json_str);
        }
        fclose(file);
        log_message(LOG_INFO, "[TRACKER] Legacy snapshot saved to %s\n", path);
    }
    cJSON_Delete(root);
}

static bool tracker_load_player_snapshot_from_file(const AppSettings *settings,
                                                   const std::string &lower_username,
                                                   PlayerLegacySnapshot *out) {
    if (!out) return false;
    char path[MAX_PATH_LENGTH];
    tracker_build_legacy_snapshot_path(settings, lower_username.c_str(), path, sizeof(path));
    if (path[0] == '\0') return false;

    cJSON *json = cJSON_from_file(path);
    if (!json) return false;

    out->stat_baselines.clear();
    out->ach_baseline_done.clear();
    out->playtime_snapshot = 0;
    out->snapshot_world_name.clear();

    cJSON *world = cJSON_GetObjectItem(json, "snapshot_world_name");
    if (cJSON_IsString(world)) out->snapshot_world_name = world->valuestring;

    cJSON *pt = cJSON_GetObjectItem(json, "playtime_snapshot");
    if (cJSON_IsNumber(pt)) out->playtime_snapshot = (long long) pt->valuedouble;

    cJSON *ach_obj = cJSON_GetObjectItem(json, "achievements");
    if (cJSON_IsObject(ach_obj)) {
        for (cJSON *c = ach_obj->child; c; c = c->next) {
            if (cJSON_IsTrue(c) && c->string) out->ach_baseline_done.insert(c->string);
        }
    }

    cJSON *stat_obj = cJSON_GetObjectItem(json, "stats");
    if (cJSON_IsObject(stat_obj)) {
        for (cJSON *c = stat_obj->child; c; c = c->next) {
            if (cJSON_IsNumber(c) && c->string) {
                out->stat_baselines[c->string] = c->valueint;
            }
        }
    }

    cJSON_Delete(json);
    log_message(LOG_INFO, "[TRACKER] Legacy snapshot loaded from %s\n", path);
    return true;
}

// Captures a fresh baseline for one player from their stats .dat. Writes to map + disk.
static const PlayerLegacySnapshot *
tracker_capture_player_legacy_snapshot(Tracker *t, const AppSettings *settings,
                                       const std::string &lower_username,
                                       const char *stats_path, const char *world_name) {
    auto *map = tracker_legacy_snap_map(t);
    if (!map) return nullptr;

    PlayerLegacySnapshot snap;
    snap.snapshot_world_name = world_name ? world_name : "";

    cJSON *stats_json = (stats_path && stats_path[0] != '\0') ? cJSON_from_file(stats_path) : nullptr;
    if (stats_json) {
        cJSON *stats_change = cJSON_GetObjectItem(stats_json, "stats-change");
        if (cJSON_IsArray(stats_change)) {
            cJSON *entry;
            cJSON_ArrayForEach(entry, stats_change) {
                cJSON *item = entry->child;
                if (!item || !item->string) continue;
                const char *key = item->string;
                int value = item->valueint;

                if (strcmp(key, "1100") == 0) snap.playtime_snapshot = value;
                snap.stat_baselines[key] = value;
                // Legacy achievements share the stats-change array (value >= 1 means earned).
                // We record any entry that's earned; the merge step filters to template IDs.
                if (value >= 1) snap.ach_baseline_done.insert(key);
            }
        }
        cJSON_Delete(stats_json);
    } else if (stats_path && stats_path[0] != '\0') {
        log_message(LOG_INFO, "[TRACKER] No legacy stats file yet for baseline capture: %s\n", stats_path);
    }

    (*map)[lower_username] = std::move(snap);
    tracker_save_player_snapshot_to_file(settings, lower_username, (*map)[lower_username]);
    log_message(LOG_INFO, "[TRACKER] Captured legacy baseline for '%s' (world '%s').\n",
                lower_username.c_str(), world_name ? world_name : "");
    return &(*map)[lower_username];
}

// Returns an up-to-date baseline for `username` + `world_name`. Loads from disk if
// a matching file exists; otherwise captures fresh from stats_path.
static const PlayerLegacySnapshot *
tracker_ensure_player_legacy_baseline(Tracker *t, const AppSettings *settings,
                                      const char *username, const char *stats_path,
                                      const char *world_name) {
    if (!t || !settings || !username || username[0] == '\0') return nullptr;
    auto *map = tracker_legacy_snap_map(t);
    if (!map) return nullptr;

    std::string lower = tracker_lower_username(username);
    const std::string world = world_name ? world_name : "";

    auto it = map->find(lower);
    if (it != map->end() && it->second.snapshot_world_name == world) {
        return &it->second;
    }

    if (it == map->end()) {
        PlayerLegacySnapshot disk_snap;
        if (tracker_load_player_snapshot_from_file(settings, lower, &disk_snap) &&
            disk_snap.snapshot_world_name == world) {
            auto ins = map->emplace(lower, std::move(disk_snap));
            return &ins.first->second;
        }
    }

    return tracker_capture_player_legacy_snapshot(t, settings, lower, stats_path, world_name);
}

int tracker_legacy_stat_baseline(const Tracker *t, const char *username, const char *root_name) {
    const auto *map = t ? static_cast<const std::unordered_map<std::string, PlayerLegacySnapshot> *>(
                              t->legacy_player_snapshots)
                        : nullptr;
    if (!map || !username || !root_name) return 0;
    auto it = map->find(tracker_lower_username(username));
    if (it == map->end() || it->second.snapshot_world_name != t->world_name) return 0;
    auto stat = it->second.stat_baselines.find(root_name);
    return stat != it->second.stat_baselines.end() ? stat->second : 0;
}

static void tracker_clear_legacy_player_snapshots(Tracker *t) {
    auto *map = tracker_legacy_snap_map(t);
    if (map) map->clear();
}

// --- Stat stage baselines (count_from_stage) -----------------------------
// A stat stage can count from the value the stat held when the stage was reached rather than from
// the stat's absolute value. The zero point is captured the first time the stage is the active one
// and persists in settings.json, so a restart mid-run keeps counting from the same point.
//
// Zero points are per player, because a multi-stage stat is summed across the lobby: each player
// counts from the value they held when they themselves first contributed to the stage, and the
// stage shows the sum of those counts. A player who joins later therefore brings 0 with them
// instead of their whole lifetime total. Solo tracking is the same store with one player in it.
static bool ms_stage_baseline_active(const SubGoal *stage) {
    return stage && stage->count_from_stage && stage->type == SUBGOAL_STAT;
}

// One player's zero point for one stat stage. `raw` is that player's own value for the stage's stat,
// recorded by the co-op merge so the zero point can be taken from it once the stage is reached, and
// `merge_cycle` says which merge pass last saw them, which is what separates the players currently
// contributing from ones who are no longer in the lobby.
struct StatStageBaseline {
    int raw = 0;
    bool raw_read = false;
    int baseline = 0;
    bool baseline_set = false;
    bool forget = false; // stored entry is void, not merely out of scope: delete it from the file
    unsigned long long merge_cycle = 0;
    std::string world; // world the zero point was taken in
    std::string stat; // stage root_name it was taken for
};

static std::unordered_map<std::string, StatStageBaseline> *stat_stage_baseline_map(Tracker *t) {
    if (!t || !t->stat_stage_baselines) return nullptr;
    return static_cast<std::unordered_map<std::string, StatStageBaseline> *>(t->stat_stage_baselines);
}

// "<uuid>|<goal_root>/<stage_id>". The part after the bar is exactly the key the entry is stored
// under inside that player's settings.json subtree.
static std::string stat_stage_key(const char *uuid, const MultiStageGoal *goal, const SubGoal *stage) {
    std::string key = (uuid && uuid[0]) ? uuid : "?";
    key += '|';
    key += goal->root_name;
    key += '/';
    key += stage->stage_id;
    return key;
}

static std::string stat_stage_file_key(const MultiStageGoal *goal, const SubGoal *stage) {
    std::string key = goal->root_name;
    key += '/';
    key += stage->stage_id;
    return key;
}

// Whether a map key belongs to this goal/stage, whichever player it is keyed under.
static bool stat_stage_key_is(const std::string &key, const std::string &file_key) {
    if (key.size() <= file_key.size()) return false;
    size_t at = key.size() - file_key.size();
    return key[at - 1] == '|' && key.compare(at, file_key.size(), file_key) == 0;
}

// Records one player's own value for a stat stage. Called for every player the co-op merge walks, so
// that a zero point can be taken from it the moment the stage turns out to be the one being worked on.
static void coop_record_stat_stage_raw(Tracker *t, const char *uuid, const MultiStageGoal *goal,
                                       const SubGoal *stage, int raw) {
    auto *map = stat_stage_baseline_map(t);
    if (!map || !ms_stage_baseline_active(stage)) return;

    StatStageBaseline &e = (*map)[stat_stage_key(uuid, goal, stage)];
    e.raw = raw;
    e.raw_read = true;
    e.merge_cycle = t->coop_merge_cycle;
    // The stat the stage tracks can be edited in the template; a zero point taken for the old one
    // means nothing for the new one.
    if (e.baseline_set && e.stat != stage->root_name) {
        e.baseline_set = false;
        e.forget = true;
        t->stat_stage_baselines_dirty = true;
    }
}

// Turns the raw per-player sums the merge accumulated into counts-since-entry, and hands a zero point
// to any player contributing to `active_stage` who does not have one yet - which is what makes a
// player who joins midway bring 0 with them instead of their whole total. A player with no zero point
// contributes nothing, so a stage nobody has reached reads 0 rather than the lobby's lifetime total.
static int ms_reached_last(const MultiStageGoal *goal, int active_stage) {
    int last = active_stage;
    if (goal && active_stage >= 0 && active_stage < goal->stage_count) {
        ms_stage_group_range(goal, active_stage, nullptr, &last);
    }
    return last;
}

static void coop_apply_stat_stage_baselines(Tracker *t, MultiStageGoal *goal, int active_stage) {
    auto *map = stat_stage_baseline_map(t);
    if (!map || !goal) return;
    const int reached_last = ms_reached_last(goal, active_stage);

    for (int j = 0; j < goal->stage_count; j++) {
        SubGoal *stage = goal->stages[j];
        if (!ms_stage_baseline_active(stage)) continue;

        const std::string file_key = stat_stage_file_key(goal, stage);
        int effective = 0;
        bool any_baseline = false;

        for (auto &kv: *map) {
            StatStageBaseline &e = kv.second;
            if (e.merge_cycle != t->coop_merge_cycle) continue; // not contributing this pass
            if (!stat_stage_key_is(kv.first, file_key)) continue;

            if (j >= active_stage && j <= reached_last && !e.baseline_set && e.raw_read) {
                e.baseline = e.raw;
                e.baseline_set = true;
                e.forget = false;
                e.world = t->world_name;
                e.stat = stage->root_name;
                t->stat_stage_baselines_dirty = true;
            }
            if (!e.baseline_set) continue;

            any_baseline = true;
            int gained = e.raw - e.baseline;
            if (gained > 0) effective += gained;
        }

        stage->stat_counting = any_baseline;
        stage->current_stat_progress = effective;
    }
}

// Whether a stat stage's current_stat_progress is a real count yet. A stage counting from when it
// was reached reports 0 until whoever it is shown for has a zero point, so an already-high stat can
// never satisfy a stage the goal has not got to.
static bool ms_stat_stage_counts(const SubGoal *stage) {
    if (!stage || !stage->count_from_stage || stage->type != SUBGOAL_STAT) return true;
    return stage->stat_counting;
}

// Records one player's own value for a stage and returns what the stage should show for them: the
// gain since their zero point, or 0 while they have none. Single-player tracking is this with one
// player; the co-op merge sums the same per-player numbers in coop_apply_stat_stage_baselines.
static int ms_stat_progress_for_player(Tracker *t, const char *uuid, const MultiStageGoal *goal,
                                       SubGoal *stage, int raw, bool *counting) {
    if (counting) *counting = true;
    if (!ms_stage_baseline_active(stage)) return raw;

    coop_record_stat_stage_raw(t, uuid, goal, stage, raw);

    auto *map = stat_stage_baseline_map(t);
    if (!map) {
        if (counting) *counting = false;
        return 0;
    }
    auto it = map->find(stat_stage_key(uuid, goal, stage));
    if (it == map->end() || !it->second.baseline_set) {
        if (counting) *counting = false;
        return 0; // stage not reached by this player yet: nothing has been counted
    }

    int gained = raw - it->second.baseline;
    return (gained > 0) ? gained : 0;
}

// The raw value this player was last seen at for a stage, and whether one has ever been seen. The
// Hermes floor needs it: a stage's progress is a count, so only raw compares meaningfully to raw.
static bool ms_stat_raw_for_player(Tracker *t, const char *uuid, const MultiStageGoal *goal,
                                   const SubGoal *stage, int *out_raw) {
    auto *map = stat_stage_baseline_map(t);
    if (!map) return false;
    auto it = map->find(stat_stage_key(uuid, goal, stage));
    if (it == map->end() || !it->second.raw_read) return false;
    if (out_raw) *out_raw = it->second.raw;
    return true;
}

// Gives the player their zero point for the stage the goal now stands on, if they are missing one,
// and zeroes what the stage shows. Returns true if a zero point was written.
static bool ms_capture_stat_baseline(Tracker *t, const char *uuid, MultiStageGoal *goal) {
    if (!goal || goal->current_stage < 0 || goal->current_stage >= goal->stage_count) return false;
    auto *map = stat_stage_baseline_map(t);
    if (!map) return false;

    bool captured = false;
    const int reached_last = ms_reached_last(goal, goal->current_stage);
    for (int j = goal->current_stage; j <= reached_last; j++) {
        SubGoal *stage = goal->stages[j];
        if (!ms_stage_baseline_active(stage)) continue;

        auto it = map->find(stat_stage_key(uuid, goal, stage));
        // No value seen yet means 0 would be a guess rather than the stat's value, so wait for a read.
        if (it == map->end() || !it->second.raw_read || it->second.baseline_set) continue;

        it->second.baseline = it->second.raw;
        it->second.baseline_set = true;
        it->second.forget = false;
        it->second.world = t->world_name;
        it->second.stat = stage->root_name;

        stage->current_stat_progress = 0;
        stage->stat_counting = true;

        log_message(LOG_INFO, "[TRACKER] Multi-stage goal '%s' stage '%s' now counts from %d.\n",
                    goal->root_name, stage->stage_id, it->second.baseline);
        captured = true;
    }
    return captured;
}

// Drops the zero points of every stage from `first` onward - for every player, since the goal moved
// back for all of them - so re-reaching one takes a fresh zero point. Returns true if anything went.
static bool ms_clear_stat_baselines_from(Tracker *t, MultiStageGoal *goal, int first) {
    if (!goal) return false;
    auto *map = stat_stage_baseline_map(t);
    if (!map) return false;
    bool cleared = false;

    for (int j = first; j < goal->stage_count; j++) {
        SubGoal *stage = goal->stages[j];
        if (!ms_stage_baseline_active(stage)) continue;

        const std::string file_key = stat_stage_file_key(goal, stage);
        bool stage_cleared = false;
        for (auto &kv: *map) {
            if (!stat_stage_key_is(kv.first, file_key) || !kv.second.baseline_set) continue;
            // Wrong rather than merely out of scope, so these go from the file as well. Left in
            // place, the loading pass would hand them straight back.
            kv.second.baseline_set = false;
            kv.second.forget = true;
            stage_cleared = true;
        }
        if (stage_cleared) {
            stage->current_stat_progress = 0;
            stage->stat_counting = false;
            cleared = true;
        }
    }
    return cleared;
}

/**
 * @brief Resets all manual progress when a world change is detected.
 * This includes custom goal progress and manual stat overrides. It then
 * saves these reset values back to settings.json.
 * @param t A pointer to the Tracker struct.
 * @param settings A pointer to the AppSettings struct.
 */
static void tracker_reset_progress_on_world_change(Tracker *t, const AppSettings *settings) {
    if (!t || !t->template_data) return;

    log_message(LOG_INFO, "[TRACKER] World change detected. Resetting custom progress and manual overrides.\n");

    for (int i = 0; i < MAX_COOP_PLAYERS + 1; i++) {
        t->coop_latched_run_completed[i] = false;
        t->coop_latched_frozen_ticks[i] = 0;
        t->coop_latched_frozen_pending[i] = false;
    }
    t->template_data->run_completed = false;
    t->template_data->frozen_play_time_ticks = 0;
    t->template_data->frozen_ticks_pending = false;
    t->template_data->speedrunigt_ms = 0;
    t->speedrunigt_last_ms = 0;
    t->speedrunigt_last_save_ticks = 0;
    t->speedrunigt_stalled = false;
    t->speedrunigt_final = false;

    // Reset custom goals
    for (int i = 0; i < t->template_data->custom_goal_count; i++) {
        TrackableItem *item = t->template_data->custom_goals[i];
        if (item) {
            item->progress = 0;
            item->done = false;
        }
    }

    // Reset stat overrides and stat values
    for (int i = 0; i < t->template_data->stat_count; i++) {
        TrackableCategory *stat_cat = t->template_data->stats[i];
        if (stat_cat) {
            stat_cat->is_manually_completed = false;
            for (int j = 0; j < stat_cat->criteria_count; j++) {
                TrackableItem *sub_stat = stat_cat->criteria[j];
                if (sub_stat) {
                    sub_stat->is_manually_completed = false;
                    sub_stat->progress = 0;
                    if (CalcStat *calc = sub_stat->calc) {
                        for (int k = 0; k < calc->ingredient_count; k++) calc->ingredients[k].value = 0.0;
                    }
                }
            }
        }
    }

    // Forget every zero point in memory: they belong to the world just left. The entries on file are
    // deliberately kept - each is stamped with its world, so it is ignored while another world is open
    // and picked back up on returning, which keeps the stages that had already been cleared there
    // cleared instead of collapsing the goal back to the first stage that counts from being reached.
    for (int i = 0; i < t->template_data->multi_stage_goal_count; i++) {
        MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
        if (!goal) continue;
        for (int j = 0; j < goal->stage_count; j++) {
            SubGoal *stage = goal->stages[j];
            if (!stage) continue;
            stage->current_stat_progress = 0;
            stage->stat_counting = false;
        }
    }
    if (auto *baselines = stat_stage_baseline_map(t)) baselines->clear();

    // Save the reset progress back to the settings file
    settings_save(settings, t->template_data, SAVE_CONTEXT_ALL);
}


// Read per-UUID settings sub-object with legacy-flat fallback.
// Returns the uuid's subtree if present; otherwise returns the section root itself
// when it looks like legacy-flat (has primitive children); otherwise nullptr.
static cJSON *get_per_uuid_progress_obj(cJSON *settings_json, const char *section, const char *uuid) {
    if (!settings_json || !section) return nullptr;
    cJSON *section_obj = cJSON_GetObjectItem(settings_json, section);
    if (!cJSON_IsObject(section_obj)) return nullptr;
    if (uuid && uuid[0] != '\0') {
        cJSON *sub = cJSON_GetObjectItem(section_obj, uuid);
        if (cJSON_IsObject(sub)) return sub;
    }
    // Legacy fallback: if section has primitive children, treat it as flat schema.
    for (cJSON *c = section_obj->child; c; c = c->next) {
        if (!cJSON_IsObject(c)) return section_obj;
    }
    return nullptr;
}

// Returns the UUID currently shown in the dropdown, or nullptr for "All Players".
static const char *tracker_current_view_uuid(const Tracker *t, const AppSettings *settings) {
    if (!t || !settings) return nullptr;
    // A selected ghost is never the local player, so returning its UUID makes the
    // view correctly read-only (it's "another player"), exactly like a roster
    // player that isn't you.
    if (t->selected_coop_ghost_idx >= 0 && t->selected_coop_ghost_uuid[0] != '\0') {
        return t->selected_coop_ghost_uuid;
    }
    int idx = t->selected_coop_player_idx;
    if (idx < 0 || idx >= settings->coop_player_count) return nullptr;
    return settings->coop_players[idx].uuid;
}

// Whether clicks on custom goals / stat checkboxes should mutate the viewed state.
// Singleplayer: always. Coop All-Players view: always (edit routes to local UUID).
// Coop specific-player view: only when the viewed UUID is the local player's.
static bool tracker_view_editable_by_self(const Tracker *t, const AppSettings *settings) {
    if (!t || !settings) return true;
    if (settings->network_mode == NETWORK_SINGLEPLAYER) return true;
    const char *view_uuid = tracker_current_view_uuid(t, settings);
    if (!view_uuid) return true;
    return settings->local_player.uuid[0] != '\0' &&
           strcmp(view_uuid, settings->local_player.uuid) == 0;
}

// True only when the player dropdown is on the local player's specific UUID
// (not All-Players, not singleplayer). HOST_ONLY policies must yield to this:
// each player can always edit their own per-UUID view.
static bool tracker_view_is_own_uuid(const Tracker *t, const AppSettings *settings) {
    if (!t || !settings) return false;
    if (settings->network_mode == NETWORK_SINGLEPLAYER) return false;
    const char *view_uuid = tracker_current_view_uuid(t, settings);
    if (!view_uuid) return false;
    return settings->local_player.uuid[0] != '\0' &&
           strcmp(view_uuid, settings->local_player.uuid) == 0;
}

// Collapse advancement criteria into group-based progress units.
// Reads each criterion's `done` flag, computes the number of progress units:
//   (distinct group IDs with >=1 done member) + (ungrouped done criteria).
// Also marks every criterion in a satisfied group as done so the renderer/overlay
// shows the entire group as completed even though only one source criterion fired.
// Returns the unit count. Pass-through when no criteria have a group set.
static int tracker_collapse_advancement_groups(TrackableCategory *adv) {
    if (!adv || adv->criteria_count <= 0) return 0;
    // When the template explicitly disables grouping for this advancement, treat every
    // criterion as ungrouped: just count completed criteria. Group strings stay in memory
    // but have no effect on progress or rendering.
    if (!adv->groups_enabled) {
        int done_count = 0;
        for (int j = 0; j < adv->criteria_count; j++) {
            if (adv->criteria[j] && adv->criteria[j]->done) done_count++;
        }
        return done_count;
    }
    static const int MAX_GROUPS = 256;
    char satisfied[MAX_GROUPS][64];
    int satisfied_count = 0;
    int ungrouped_done = 0;
    for (int j = 0; j < adv->criteria_count; j++) {
        TrackableItem *crit = adv->criteria[j];
        if (!crit) continue;
        if (crit->group[0] == '\0') {
            if (crit->done) ungrouped_done++;
            continue;
        }
        if (!crit->done) continue;
        bool already = false;
        for (int s = 0; s < satisfied_count; s++) {
            if (strcmp(satisfied[s], crit->group) == 0) {
                already = true;
                break;
            }
        }
        if (!already && satisfied_count < MAX_GROUPS) {
            strncpy(satisfied[satisfied_count], crit->group, sizeof(satisfied[0]) - 1);
            satisfied[satisfied_count][sizeof(satisfied[0]) - 1] = '\0';
            satisfied_count++;
        }
    }
    for (int j = 0; j < adv->criteria_count; j++) {
        TrackableItem *crit = adv->criteria[j];
        if (!crit || crit->group[0] == '\0' || crit->done) continue;
        for (int s = 0; s < satisfied_count; s++) {
            if (strcmp(satisfied[s], crit->group) == 0) {
                crit->done = true;
                break;
            }
        }
    }
    return satisfied_count + ungrouped_done;
}

// Count group-collapsed progress units for an advancement given a "done" flag array
// (0 = not done, non-zero = done) indexed parallel to adv->criteria.
// Non-mutating; used by coop merge to compare players without touching live state.
static int tracker_count_groups_from_flags(const TrackableCategory *adv, const char *flags) {
    if (!adv || adv->criteria_count <= 0 || !flags) return 0;
    if (!adv->groups_enabled) {
        int done_count = 0;
        for (int j = 0; j < adv->criteria_count; j++) {
            if (flags[j]) done_count++;
        }
        return done_count;
    }
    static const int MAX_GROUPS = 256;
    char satisfied[MAX_GROUPS][64];
    int satisfied_count = 0;
    int ungrouped_done = 0;
    for (int j = 0; j < adv->criteria_count; j++) {
        const TrackableItem *crit = adv->criteria[j];
        if (!crit) continue;
        if (crit->group[0] == '\0') {
            if (flags[j]) ungrouped_done++;
            continue;
        }
        if (!flags[j]) continue;
        bool already = false;
        for (int s = 0; s < satisfied_count; s++) {
            if (strcmp(satisfied[s], crit->group) == 0) {
                already = true;
                break;
            }
        }
        if (!already && satisfied_count < MAX_GROUPS) {
            strncpy(satisfied[satisfied_count], crit->group, sizeof(satisfied[0]) - 1);
            satisfied[satisfied_count][sizeof(satisfied[0]) - 1] = '\0';
            satisfied_count++;
        }
    }
    return satisfied_count + ungrouped_done;
}

// Compute the static (template-only) progress denominator for an advancement:
// (distinct group IDs) + (ungrouped criteria). Equals criteria_count when no groups set.
static int tracker_compute_progress_total(const TrackableCategory *adv) {
    if (!adv || adv->criteria_count <= 0) return 0;
    if (!adv->groups_enabled) return adv->criteria_count;
    static const int MAX_GROUPS = 256;
    char seen[MAX_GROUPS][64];
    int seen_count = 0;
    int ungrouped = 0;
    for (int j = 0; j < adv->criteria_count; j++) {
        const TrackableItem *crit = adv->criteria[j];
        if (!crit) continue;
        if (crit->group[0] == '\0') {
            ungrouped++;
            continue;
        }
        bool already = false;
        for (int s = 0; s < seen_count; s++) {
            if (strcmp(seen[s], crit->group) == 0) {
                already = true;
                break;
            }
        }
        if (!already && seen_count < MAX_GROUPS) {
            strncpy(seen[seen_count], crit->group, sizeof(seen[0]) - 1);
            seen[seen_count][sizeof(seen[0]) - 1] = '\0';
            seen_count++;
        }
    }
    return seen_count + ungrouped;
}

static int calc_stat_progress(const CalcStat *calc) {
    double values[CALC_MAX_INGREDIENTS] = {};
    for (int i = 0; i < calc->ingredient_count; i++) {
        values[calc->ingredients[i].letter] = calc->ingredients[i].value;
    }
    return calc_result_to_progress(calc_formula_evaluate(calc->formula, values, calc->known_mask),
                                   calc->allow_negative);
}

// <=1.6.4: the "stats-change" entry {"<id>": value} for one stat, nullptr when the player has none.
static const cJSON *legacy_stats_change_entry(const cJSON *stats_change, const char *key) {
    const cJSON *stat_entry;
    cJSON_ArrayForEach(stat_entry, stats_change) {
        const cJSON *item = stat_entry->child;
        if (item && item->string && strcmp(item->string, key) == 0) return item;
    }
    return nullptr;
}

// <=1.6.4: stats count across worlds, so each ingredient counts from the world's baseline, like a plain stat.
static int calc_stat_read_legacy(CalcStat *calc, const cJSON *stats_change,
                                 const std::unordered_map<std::string, int> *stat_baselines) {
    for (int i = 0; i < calc->ingredient_count; i++) {
        CalcIngredient *ing = &calc->ingredients[i];
        const cJSON *item = legacy_stats_change_entry(stats_change, ing->root_name);
        double value = cJSON_IsNumber(item) ? item->valuedouble : 0.0;
        if (stat_baselines) {
            auto it = stat_baselines->find(ing->root_name);
            if (it != stat_baselines->end()) value -= it->second;
        }
        ing->value = value > 0.0 ? value : 0.0;
    }
    return calc_stat_progress(calc);
}

/**
 * @brief (Era 1: 1.0-1.6.4) Parses legacy .dat stats files.
 *
 * `baseline` is the local player's pre-world baseline (or nullptr when
 * StatsPerWorld is enabled and no baseline is used). Stats are baseline-
 * subtracted; done_in_snapshot is set from the baseline's achievement set.
 */
static void tracker_update_stats_legacy(Tracker *t, const cJSON *player_stats_json, const char *uuid,
                                        const PlayerLegacySnapshot *baseline) {
    if (!player_stats_json) return;

    cJSON *stats_change = cJSON_GetObjectItem(player_stats_json, "stats-change");
    if (!cJSON_IsArray(stats_change)) return;

    // Reset achievement counts before updating
    t->template_data->advancements_completed_count = 0;

    // Loop to update achievement progress
    for (int i = 0; i < t->template_data->advancement_count; i++) {
        TrackableCategory *ach = t->template_data->advancements[i];
        bool is_currently_done = false;

        cJSON *stat_entry;
        cJSON_ArrayForEach(stat_entry, stats_change) {
            cJSON *item = stat_entry->child;
            if (item && strcmp(item->string, ach->root_name) == 0 && item->valueint >= 1) {
                is_currently_done = true;
                break;
            }
        }
        ach->done = is_currently_done;
        ach->done_in_snapshot = baseline &&
                                baseline->ach_baseline_done.find(ach->root_name) !=
                                baseline->ach_baseline_done.end();

        // If the achievement is marked as done in the player's file,
        // it should always count towards the total, regardless of the snapshot.
        if (ach->done) t->template_data->advancements_completed_count++;
    }

    cJSON *settings_json = cJSON_from_file(get_settings_file_path());
    cJSON *override_obj = get_per_uuid_progress_obj(settings_json, "stat_progress_override", uuid);

    t->template_data->play_time_ticks = 0;
    t->template_data->frozen_play_time_ticks = 0;
    t->template_data->run_completed = false;
    t->template_data->frozen_ticks_pending = false;
    t->template_data->speedrunigt_ms = 0;
    t->template_data->stats_completed_count = 0;
    t->template_data->stats_completed_criteria_count = 0;

    for (int i = 0; i < t->template_data->stat_count; i++) {
        TrackableCategory *stat_cat = t->template_data->stats[i];
        stat_cat->completed_criteria_count = 0;

        // Check for parent override
        cJSON *parent_override = override_obj ? cJSON_GetObjectItem(override_obj, stat_cat->root_name) : nullptr;
        bool parent_forced_true = cJSON_IsBool(parent_override) && cJSON_IsTrue(parent_override);
        stat_cat->is_manually_completed = parent_forced_true;

        // Loop through each SUB-STAT
        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];

            // Always get live progress from file first
            sub_stat->progress = 0;
            if (sub_stat->calc) {
                sub_stat->progress = calc_stat_read_legacy(sub_stat->calc, stats_change,
                                                           baseline ? &baseline->stat_baselines : nullptr);
            } else {
                cJSON *stat_entry;
                cJSON_ArrayForEach(stat_entry, stats_change) {
                    cJSON *item = stat_entry->child;
                    if (item && strcmp(item->string, sub_stat->root_name) == 0) {
                        int baseline_val = 0;
                        if (baseline) {
                            auto it = baseline->stat_baselines.find(sub_stat->root_name);
                            if (it != baseline->stat_baselines.end()) baseline_val = it->second;
                        }
                        int diff = item->valueint - baseline_val;
                        sub_stat->progress = diff > 0 ? diff : 0;
                        break;
                    }
                }
            }

            // When completed through playing
            bool naturally_done = (sub_stat->goal > 0 && sub_stat->progress >= sub_stat->goal);

            // For single-criterion stats, the override key is the parent's.
            // For multi-criterion, it's the specific sub-stat key.
            // Creates ONE criteria behind the scenes, even if template doesn't have "criteria" field
            cJSON *sub_override;
            if (stat_cat->criteria_count == 1) {
                // WHEN IT HAS NO SUB-STATS
                sub_override = parent_override;
            } else {
                // Multi-criterion
                char sub_stat_key[512];
                snprintf(sub_stat_key, sizeof(sub_stat_key), "%s.criteria.%s", stat_cat->root_name,
                         sub_stat->root_name);
                sub_override = override_obj ? cJSON_GetObjectItem(override_obj, sub_stat_key) : nullptr;
            }

            bool sub_forced_true = cJSON_IsBool(sub_override) && cJSON_IsTrue(sub_override);
            sub_stat->is_manually_completed = sub_forced_true;


            // Sub-stat is done if it's naturally completed OR manually forced to be true (sub-stat or parent)
            sub_stat->done = naturally_done || sub_forced_true || parent_forced_true;

            // Increment category's completed count
            if (sub_stat->done) {
                stat_cat->completed_criteria_count++;
            }
        }

        // Determine final 'done' status for PARENT category
        bool all_children_done = (stat_cat->criteria_count > 0 && stat_cat->completed_criteria_count >= stat_cat->
                                  criteria_count);

        // A category is done if all its children are done OR it's manually forced to be true
        stat_cat->done = all_children_done || parent_forced_true;

        if (stat_cat->done) t->template_data->stats_completed_count++;
        t->template_data->stats_completed_criteria_count += stat_cat->completed_criteria_count;
    }

    // Handle playtime separately
    cJSON *stat_entry;
    cJSON_ArrayForEach(stat_entry, stats_change) {
        cJSON *item = stat_entry->child;
        if (item && strcmp(item->string, "1100") == 0) {
            long long baseline_pt = baseline ? baseline->playtime_snapshot : 0;
            long long diff = item->valueint - baseline_pt;
            t->template_data->play_time_ticks = (diff > 0) ? diff : 0;
            break;
        }
    }

    cJSON_Delete(settings_json);
}

// 1.7.2 - 1.12.2: flat stat keys like "stat.mineBlock.minecraft.tnt".
static int calc_stat_read_mid(CalcStat *calc, const cJSON *player_stats_json) {
    for (int i = 0; i < calc->ingredient_count; i++) {
        CalcIngredient *ing = &calc->ingredients[i];
        cJSON *entry = cJSON_GetObjectItem(player_stats_json, ing->root_name);
        ing->value = cJSON_IsNumber(entry) ? entry->valuedouble : 0.0;
    }
    return calc_stat_progress(calc);
}

// 1.13+: "stats" -> category -> item.
static int calc_stat_read_modern(CalcStat *calc, const cJSON *stats_obj) {
    for (int i = 0; i < calc->ingredient_count; i++) {
        CalcIngredient *ing = &calc->ingredients[i];
        ing->value = 0.0;
        if (ing->stat_category_key[0] == '\0') continue;
        cJSON *category_obj = cJSON_GetObjectItem(stats_obj, ing->stat_category_key);
        cJSON *entry = category_obj ? cJSON_GetObjectItem(category_obj, ing->stat_item_key) : nullptr;
        if (cJSON_IsNumber(entry)) ing->value = entry->valuedouble;
    }
    return calc_stat_progress(calc);
}

// Co-op: one player's raw ingredient values, keyed by ingredient root name. Raw game stats only
// count up inside a world, so a stored value is never lowered.
struct CalcPlayerValues {
    std::string uuid;
    std::unordered_map<std::string, double> raw;
};

// Keyed by lowercase UUID.
using CalcPlayerStore = std::unordered_map<std::string, CalcPlayerValues>;

static CalcPlayerValues *calc_player_values(Tracker *t, const char *uuid) {
    auto *store = static_cast<CalcPlayerStore *>(t->calc_player_store);
    if (!store || !uuid || uuid[0] == '\0') return nullptr;
    std::string key(uuid);
    for (char &c: key) c = (char) tolower((unsigned char) c);
    CalcPlayerValues &values = (*store)[key];
    if (values.uuid.empty()) values.uuid = uuid;
    return &values;
}

static int calc_stat_progress_for_player(const CalcStat *calc, const CalcPlayerValues *player) {
    double values[CALC_MAX_INGREDIENTS] = {};
    if (player) {
        for (int i = 0; i < calc->ingredient_count; i++) {
            auto it = player->raw.find(calc->ingredients[i].root_name);
            if (it != player->raw.end()) values[calc->ingredients[i].letter] = it->second;
        }
    }
    return calc_result_to_progress(calc_formula_evaluate(calc->formula, values, calc->known_mask),
                                   calc->allow_negative);
}

// The lobby's merged value. HIGHEST: the highest player's result. CUMULATIVE: the formula over every
// player's ingredients added up, so one player's pickups and another's placements cancel out and
// rounding happens once.
static int calc_stat_progress_merged(Tracker *t, const CalcStat *calc, CoopStatMerge merge_mode,
                                     const char **out_contributor) {
    if (out_contributor) *out_contributor = nullptr;
    auto *store = static_cast<CalcPlayerStore *>(t->calc_player_store);
    if (!store) return 0;

    if (merge_mode == COOP_STAT_CUMULATIVE) {
        double values[CALC_MAX_INGREDIENTS] = {};
        for (const auto &entry: *store) {
            for (int i = 0; i < calc->ingredient_count; i++) {
                auto it = entry.second.raw.find(calc->ingredients[i].root_name);
                if (it != entry.second.raw.end()) values[calc->ingredients[i].letter] += it->second;
            }
        }
        return calc_result_to_progress(calc_formula_evaluate(calc->formula, values, calc->known_mask),
                                       calc->allow_negative);
    }

    int merged = 0;
    bool any = false;
    for (const auto &entry: *store) {
        int value = calc_stat_progress_for_player(calc, &entry.second);
        if (!any || value > merged) {
            merged = value;
            if (out_contributor) *out_contributor = entry.second.uuid.c_str();
        }
        any = true;
    }
    return merged;
}

// Co-op: stores one player's ingredient values from their stats file.
static void coop_store_calc_values(Tracker *t, const char *uuid, const cJSON *player_stats_json,
                                   MC_Version version) {
    if (!player_stats_json) return;
    CalcPlayerValues *player = calc_player_values(t, uuid);
    if (!player) return;
    const bool legacy = (version <= MC_VERSION_1_6_4);
    const bool modern = (version >= MC_VERSION_1_13);
    const cJSON *stats_obj = modern ? cJSON_GetObjectItem(player_stats_json, "stats") : nullptr;
    if (modern && !stats_obj) return;
    const cJSON *stats_change = legacy ? cJSON_GetObjectItem(player_stats_json, "stats-change") : nullptr;
    if (legacy && !cJSON_IsArray(stats_change)) return;

    for (int i = 0; i < t->template_data->stat_count; i++) {
        TrackableCategory *stat_cat = t->template_data->stats[i];
        if (!stat_cat) continue;
        for (int j = 0; j < stat_cat->criteria_count; j++) {
            const CalcStat *calc = stat_cat->criteria[j] ? stat_cat->criteria[j]->calc : nullptr;
            if (!calc) continue;
            for (int k = 0; k < calc->ingredient_count; k++) {
                const CalcIngredient *ing = &calc->ingredients[k];
                const cJSON *entry = nullptr;
                if (legacy) {
                    entry = legacy_stats_change_entry(stats_change, ing->root_name);
                } else if (modern) {
                    if (ing->stat_category_key[0] == '\0') continue;
                    const cJSON *category_obj = cJSON_GetObjectItem(stats_obj, ing->stat_category_key);
                    entry = category_obj ? cJSON_GetObjectItem(category_obj, ing->stat_item_key) : nullptr;
                } else {
                    entry = cJSON_GetObjectItem(player_stats_json, ing->root_name);
                }
                if (!cJSON_IsNumber(entry)) continue;
                double &slot = player->raw[ing->root_name];
                if (entry->valuedouble > slot) slot = entry->valuedouble;
            }
        }
    }
}

// Co-op disk merge: folds one player into the template's Calculated Stats, like coop_merge_stats_*
// does for plain stats. CUMULATIVE adds the player's ingredients onto the running totals kept in the
// stat's own ingredient values (zeroed by coop_reset_template_progress) and recomputes; HIGHEST keeps
// the higher result.
static void coop_merge_calc_stats(Tracker *t, const char *uuid, CoopStatMerge merge_mode) {
    CalcPlayerValues *player = calc_player_values(t, uuid);
    for (int i = 0; i < t->template_data->stat_count; i++) {
        TrackableCategory *stat_cat = t->template_data->stats[i];
        if (!stat_cat) continue;
        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];
            if (!sub_stat || !sub_stat->calc) continue;
            CalcStat *calc = sub_stat->calc;
            if (merge_mode == COOP_STAT_CUMULATIVE) {
                for (int k = 0; player && k < calc->ingredient_count; k++) {
                    auto it = player->raw.find(calc->ingredients[k].root_name);
                    if (it != player->raw.end()) calc->ingredients[k].value += it->second;
                }
                sub_stat->progress = calc_stat_progress(calc);
                continue;
            }
            int value = calc_stat_progress_for_player(calc, player);
            if (sub_stat->highest_contributor_uuid[0] == '\0' || value > sub_stat->progress) {
                sub_stat->progress = value;
                if (uuid && uuid[0] != '\0') {
                    strncpy(sub_stat->highest_contributor_uuid, uuid, sizeof(sub_stat->highest_contributor_uuid) - 1);
                    sub_stat->highest_contributor_uuid[sizeof(sub_stat->highest_contributor_uuid) - 1] = '\0';
                }
            }
        }
    }
}

/**
 * @brief (Era 2: 1.7.2-1.11.2) Parses unified JSON with achievements and stats.
 */
static void tracker_update_achievements_and_stats_mid(Tracker *t, const cJSON *player_stats_json, const char *uuid) {
    if (!player_stats_json) return;

    t->template_data->advancements_completed_count = 0;
    t->template_data->completed_criteria_count = 0;
    t->template_data->play_time_ticks = 0;
    t->template_data->frozen_play_time_ticks = 0;
    t->template_data->run_completed = false;
    t->template_data->frozen_ticks_pending = false;
    t->template_data->speedrunigt_ms = 0;

    for (int i = 0; i < t->template_data->advancement_count; i++) {
        TrackableCategory *ach = t->template_data->advancements[i];
        ach->completed_criteria_count = 0;
        ach->done = false; // Reset done status
        ach->all_template_criteria_met = false;

        cJSON *ach_entry = cJSON_GetObjectItem(player_stats_json, ach->root_name);
        if (!ach_entry) continue;

        // First, update the progress of all criteria defined in the template
        if (ach->criteria_count > 0) {
            cJSON *progress_array = cJSON_GetObjectItem(ach_entry, "progress");
            if (cJSON_IsArray(progress_array)) {
                for (int j = 0; j < ach->criteria_count; j++) {
                    TrackableItem *crit = ach->criteria[j];
                    crit->done = false; // Reset criteria status
                    cJSON *progress_item;
                    cJSON_ArrayForEach(progress_item, progress_array) {
                        if (cJSON_IsString(progress_item) && strcmp(progress_item->valuestring, crit->root_name) == 0) {
                            crit->done = true;
                            break;
                        }
                    }
                }
            }
            ach->completed_criteria_count = tracker_collapse_advancement_groups(ach);
        }

        // Determine if the game file considers the achievement done
        bool game_is_done = false;
        if (cJSON_IsNumber(ach_entry)) {
            // Case for simple achievements, e.g. "achievement.buildHoe": 1
            game_is_done = (ach_entry->valueint >= 1);
        } else if (cJSON_IsObject(ach_entry)) {
            // Casse for complex achievements, e.g. "achievement.exploreAllBiomes": {"value": 1, "progress":["Forest", ...]}
            cJSON *value_item = cJSON_GetObjectItem(ach_entry, "value");
            game_is_done = (cJSON_IsNumber(value_item) && value_item->valueint >= 1);
        }

        // Determine final 'done' status either when all criteria from template are done or game says so
        if (ach->criteria_count > 0) {
            // Explicitly set the new flag for hiding logic
            ach->all_template_criteria_met = (ach->completed_criteria_count >= ach->criteria_progress_total);
            ach->done = game_is_done || ach->all_template_criteria_met;
        } else {
            ach->all_template_criteria_met = game_is_done;
            ach->done = game_is_done;
        }

        // Increment completed achievement count
        if (ach->done) t->template_data->advancements_completed_count++;
        t->template_data->completed_criteria_count += ach->completed_criteria_count;
    }

    // Stats logic with sub-stats
    cJSON *settings_json = cJSON_from_file(get_settings_file_path());
    cJSON *override_obj = get_per_uuid_progress_obj(settings_json, "stat_progress_override", uuid);

    t->template_data->stats_completed_count = 0;
    t->template_data->stats_completed_criteria_count = 0;

    for (int i = 0; i < t->template_data->stat_count; i++) {
        // Iterate through stats
        TrackableCategory *stat_cat = t->template_data->stats[i];
        stat_cat->completed_criteria_count = 0;

        cJSON *parent_override = override_obj ? cJSON_GetObjectItem(override_obj, stat_cat->root_name) : nullptr;
        bool parent_forced_true = cJSON_IsBool(parent_override) && cJSON_IsTrue(parent_override);
        stat_cat->is_manually_completed = parent_forced_true;

        // Iterate through sub-stats
        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];

            if (sub_stat->calc) {
                sub_stat->progress = calc_stat_read_mid(sub_stat->calc, player_stats_json);
            } else {
                cJSON *stat_entry = cJSON_GetObjectItem(player_stats_json, sub_stat->root_name);
                sub_stat->progress = cJSON_IsNumber(stat_entry) ? stat_entry->valueint : 0;
            }

            // Determine natural completion
            bool naturally_done = (sub_stat->goal > 0 && sub_stat->progress >= sub_stat->goal);

            // Check for sub-stat override
            cJSON *sub_override;
            // If there are no sub-stats, use parent override (NO ".criteria." used for "regular" stats)
            // Creates ONE criteria behind the scenes, even if template doesn't have "criteria" field
            if (stat_cat->criteria_count == 1) {
                sub_override = parent_override;
            } else {
                char sub_stat_key[512];
                snprintf(sub_stat_key, sizeof(sub_stat_key), "%s.criteria.%s", stat_cat->root_name,
                         sub_stat->root_name);
                sub_override = override_obj ? cJSON_GetObjectItem(override_obj, sub_stat_key) : nullptr;
            }

            bool sub_forced_true = cJSON_IsBool(sub_override) && cJSON_IsTrue(sub_override);
            sub_stat->is_manually_completed = sub_forced_true;


            // Either naturally done OR manually overridden to be true  (itself or by parent)
            sub_stat->done = naturally_done || sub_forced_true || parent_forced_true;

            // Increment completed count
            if (sub_stat->done) stat_cat->completed_criteria_count++;
        }

        bool all_children_done = (stat_cat->criteria_count > 0 && stat_cat->completed_criteria_count >= stat_cat->
                                  criteria_count);

        // Either all children done OR parent manually overridden to be true
        stat_cat->done = all_children_done || parent_forced_true;

        if (stat_cat->done) t->template_data->stats_completed_count++;
        t->template_data->stats_completed_criteria_count += stat_cat->completed_criteria_count;
    }

    cJSON_Delete(settings_json);

    // Update mid-era playtime
    cJSON *play_time_entry = cJSON_GetObjectItem(player_stats_json, "stat.playOneMinute");
    if (cJSON_IsNumber(play_time_entry)) {
        t->template_data->play_time_ticks = (long long) play_time_entry->valuedouble;
    }
}

/**
 * @brief (Era 2/3: 1.7.2-1.12.2) Parses mid-era flat JSON stats files.
 * Specifically used for 1.12-1.12.2 as it has modern advancements, but mid-era stats formats.
 */
static void tracker_update_stats_mid(Tracker *t, const cJSON *player_stats_json, cJSON *settings_json,
                                     const char *uuid) {
    if (!player_stats_json) return;

    // Stats logic with sub-stats
    cJSON *override_obj = get_per_uuid_progress_obj(settings_json, "stat_progress_override", uuid);

    t->template_data->stats_completed_count = 0;
    t->template_data->stats_completed_criteria_count = 0;

    for (int i = 0; i < t->template_data->stat_count; i++) {
        // Iterate through stats
        TrackableCategory *stat_cat = t->template_data->stats[i];
        stat_cat->completed_criteria_count = 0;

        cJSON *parent_override = override_obj ? cJSON_GetObjectItem(override_obj, stat_cat->root_name) : nullptr;
        bool parent_forced_true = cJSON_IsBool(parent_override) && cJSON_IsTrue(parent_override);
        stat_cat->is_manually_completed = parent_forced_true;

        // Iterate through sub-stats
        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];

            if (sub_stat->calc) {
                sub_stat->progress = calc_stat_read_mid(sub_stat->calc, player_stats_json);
            } else {
                cJSON *stat_entry = cJSON_GetObjectItem(player_stats_json, sub_stat->root_name);
                sub_stat->progress = cJSON_IsNumber(stat_entry) ? stat_entry->valueint : 0;
            }

            // Determine natural completion
            bool naturally_done = (sub_stat->goal > 0 && sub_stat->progress >= sub_stat->goal);

            // Check for sub-stat override
            cJSON *sub_override;
            // If there are no sub-stats, use parent override (NO ".criteria." used for "regular" stats)
            // Creates ONE criteria behind the scenes, even if template doesn't have "criteria" field
            if (stat_cat->criteria_count == 1) {
                sub_override = parent_override;
            } else {
                char sub_stat_key[512];
                snprintf(sub_stat_key, sizeof(sub_stat_key), "%s.criteria.%s", stat_cat->root_name,
                         sub_stat->root_name);
                sub_override = override_obj ? cJSON_GetObjectItem(override_obj, sub_stat_key) : nullptr;
            }

            bool sub_forced_true = cJSON_IsBool(sub_override) && cJSON_IsTrue(sub_override);
            sub_stat->is_manually_completed = sub_forced_true;


            // Either naturally done OR manually overridden to be true  (itself or by parent)
            sub_stat->done = naturally_done || sub_forced_true || parent_forced_true;

            // Increment completed count
            if (sub_stat->done) stat_cat->completed_criteria_count++;
        }

        bool all_children_done = (stat_cat->criteria_count > 0 && stat_cat->completed_criteria_count >= stat_cat->
                                  criteria_count);

        // Either all children done OR parent manually overridden to be true
        stat_cat->done = all_children_done || parent_forced_true;

        if (stat_cat->done) t->template_data->stats_completed_count++;
        t->template_data->stats_completed_criteria_count += stat_cat->completed_criteria_count;
    }

    // Update mid-era playtime
    cJSON *play_time_entry = cJSON_GetObjectItem(player_stats_json, "stat.playOneMinute");
    if (cJSON_IsNumber(play_time_entry)) {
        t->template_data->play_time_ticks = (long long) play_time_entry->valuedouble;
    }
}

/**
 * @brief (Era 3: 1.12+) Updates advancement progress from modern JSON files.
 * It marks an advancement as completed if all of its criteria within the template are completed.
 * @param t Pointer to the tracker struct.
 * @param player_adv_json Pointer to the player advancements cJSON object.
 */
static void tracker_update_advancements_modern(Tracker *t, const cJSON *player_adv_json) {
    if (!player_adv_json) return;

    t->template_data->advancements_completed_count = 0;
    t->template_data->completed_criteria_count = 0;

    for (int i = 0; i < t->template_data->advancement_count; i++) {
        TrackableCategory *adv = t->template_data->advancements[i];
        adv->completed_criteria_count = 0;
        adv->done = false; // Reset done status before re-evaluating
        adv->all_template_criteria_met = false;

        cJSON *player_entry = cJSON_GetObjectItem(player_adv_json, adv->root_name);
        // take root name (from template) from player advancements
        if (player_entry) {
            // Always update criteria progress first
            cJSON *player_criteria = cJSON_GetObjectItem(player_entry, "criteria");
            if (player_criteria && adv->criteria_count > 0) {
                // If the template has criteria, check them against player data
                for (int j = 0; j < adv->criteria_count; j++) {
                    TrackableItem *crit = adv->criteria[j];
                    crit->done = cJSON_HasObjectItem(player_criteria, crit->root_name);
                }
                adv->completed_criteria_count = tracker_collapse_advancement_groups(adv);
            }

            // Determine 'done' status when all criteria within the template are done OR the game file marks it as done
            bool game_is_done = cJSON_IsTrue(cJSON_GetObjectItem(player_entry, "done"));
            if (adv->criteria_count > 0) {
                // If template has criteria, it's done if the game says so OR all criteria are done
                // Explicitly set the new flag for hiding logic
                adv->all_template_criteria_met = (adv->completed_criteria_count >= adv->criteria_progress_total);
                adv->done = game_is_done || adv->all_template_criteria_met;
            } else {
                // If no criteria are in the template, fall back to the game file's "done" status
                adv->all_template_criteria_met = game_is_done;
                adv->done = game_is_done;
            }

            // Increment completed advancement count when it's NOT a recipe
            if (adv->done && !adv->is_recipe) t->template_data->advancements_completed_count++;
        } else {
            // If the advancement doesn't exist in the player file, it's not done and neither are its criteria
            adv->done = false;
            for (int j = 0; j < adv->criteria_count; j++) {
                adv->criteria[j]->done = false;
            }
        }
        // Add completed criteria count for progress calculation
        t->template_data->completed_criteria_count += adv->completed_criteria_count;
    }
}

/**
 * @brief (Era 3: 1.12+) Updates stat progress from modern JSON files.
 */
static void tracker_update_stats_modern(Tracker *t, const cJSON *player_stats_json, cJSON *settings_json,
                                        MC_Version version, const char *uuid) {
    if (!player_stats_json) return;

    cJSON *stats_obj = cJSON_GetObjectItem(player_stats_json, "stats");
    if (!stats_obj) return;

    // Get the playtime
    cJSON *custom_stats = cJSON_GetObjectItem(stats_obj, "minecraft:custom");
    if (custom_stats) {
        // Use play_one_minute for 1.12 -> 1.16.5 and play_time for 1.17+
        const char *playtime_key = (version >= MC_VERSION_1_17) ? "minecraft:play_time" : "minecraft:play_one_minute";
        cJSON *play_time = cJSON_GetObjectItem(custom_stats, playtime_key);
        if (cJSON_IsNumber(play_time)) {
            t->template_data->play_time_ticks = (long long) play_time->valuedouble;
        }
    }

    // Manually override the stat progress
    cJSON *override_obj = get_per_uuid_progress_obj(settings_json, "stat_progress_override", uuid);

    t->template_data->stats_completed_count = 0;
    t->template_data->stats_completed_criteria_count = 0;

    for (int i = 0; i < t->template_data->stat_count; i++) {
        TrackableCategory *stat_cat = t->template_data->stats[i];
        stat_cat->completed_criteria_count = 0;

        // Override check
        cJSON *parent_override = override_obj ? cJSON_GetObjectItem(override_obj, stat_cat->root_name) : nullptr;
        bool parent_forced_true = cJSON_IsBool(parent_override) && cJSON_IsTrue(parent_override);
        stat_cat->is_manually_completed = parent_forced_true;

        // Loop through all sub stats
        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];
            sub_stat->progress = 0;

            char root_name_copy[192];
            strncpy(root_name_copy, sub_stat->root_name, sizeof(root_name_copy) - 1);
            root_name_copy[sizeof(root_name_copy) - 1] = '\0';

            // Use pre-parsed keys for lookup
            if (sub_stat->calc) {
                sub_stat->progress = calc_stat_read_modern(sub_stat->calc, stats_obj);
            } else if (sub_stat->stat_category_key[0] != '\0') {
                cJSON *category_obj = cJSON_GetObjectItem(stats_obj, sub_stat->stat_category_key);
                if (category_obj) {
                    cJSON *stat_value = cJSON_GetObjectItem(category_obj, sub_stat->stat_item_key);
                    if (cJSON_IsNumber(stat_value)) {
                        sub_stat->progress = stat_value->valueint;
                    }
                }
            }

            // Determine natural completion
            bool naturally_done = (sub_stat->goal > 0 && sub_stat->progress >= sub_stat->goal);

            cJSON *sub_override;
            // If there are no sub stats, so "regular" stat doesn't use ".criteria.", then just counts as parent
            // Creates ONE criteria behind the scenes, even if template doesn't have "criteria" field
            if (stat_cat->criteria_count == 1) {
                sub_override = parent_override;
            } else {
                char sub_stat_key[512];
                snprintf(sub_stat_key, sizeof(sub_stat_key), "%s.criteria.%s", stat_cat->root_name,
                         sub_stat->root_name);
                sub_override = override_obj ? cJSON_GetObjectItem(override_obj, sub_stat_key) : nullptr;
            }
            bool sub_forced_true = cJSON_IsBool(sub_override) && cJSON_IsTrue(sub_override);
            sub_stat->is_manually_completed = sub_forced_true;

            // Either naturally done OR manually overridden to true (itself OR parent)
            sub_stat->done = naturally_done || sub_forced_true || parent_forced_true;

            if (sub_stat->done) stat_cat->completed_criteria_count++;
        }

        bool all_children_done = (stat_cat->criteria_count > 0 && stat_cat->completed_criteria_count >= stat_cat->
                                  criteria_count);

        stat_cat->done = all_children_done || parent_forced_true;

        // Update the percentage progress properly
        if (stat_cat->done) t->template_data->stats_completed_count++;
        t->template_data->stats_completed_criteria_count += stat_cat->completed_criteria_count;
    }
}

/**
 * @brief Applies the manual stat overrides from settings.json without a stats file.
 * Every era's stat loader returns before touching the overrides when the player has no stats
 * file (no world open), so after a template reload the freshly parsed stats would stay unticked
 * even though the override is still on disk. Progress is left as it is; only the manual
 * completion flags, done flags and the completion counts are recomputed.
 */
static void tracker_apply_stat_overrides_without_file(Tracker *t, cJSON *settings_json, const char *uuid) {
    cJSON *override_obj = get_per_uuid_progress_obj(settings_json, "stat_progress_override", uuid);

    t->template_data->stats_completed_count = 0;
    t->template_data->stats_completed_criteria_count = 0;

    for (int i = 0; i < t->template_data->stat_count; i++) {
        TrackableCategory *stat_cat = t->template_data->stats[i];
        if (!stat_cat) continue;
        stat_cat->completed_criteria_count = 0;

        cJSON *parent_override = override_obj ? cJSON_GetObjectItem(override_obj, stat_cat->root_name) : nullptr;
        bool parent_forced_true = cJSON_IsBool(parent_override) && cJSON_IsTrue(parent_override);
        stat_cat->is_manually_completed = parent_forced_true;

        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];
            if (!sub_stat) continue;
            bool naturally_done = (sub_stat->goal > 0 && sub_stat->progress >= sub_stat->goal);

            cJSON *sub_override;
            if (stat_cat->criteria_count == 1) {
                sub_override = parent_override;
            } else {
                char sub_stat_key[512];
                snprintf(sub_stat_key, sizeof(sub_stat_key), "%s.criteria.%s", stat_cat->root_name,
                         sub_stat->root_name);
                sub_override = override_obj ? cJSON_GetObjectItem(override_obj, sub_stat_key) : nullptr;
            }
            bool sub_forced_true = cJSON_IsBool(sub_override) && cJSON_IsTrue(sub_override);
            sub_stat->is_manually_completed = sub_forced_true;

            sub_stat->done = naturally_done || sub_forced_true || parent_forced_true;
            if (sub_stat->done) stat_cat->completed_criteria_count++;
        }

        bool all_children_done = (stat_cat->criteria_count > 0 &&
                                  stat_cat->completed_criteria_count >= stat_cat->criteria_count);
        stat_cat->done = all_children_done || parent_forced_true;

        if (stat_cat->done) t->template_data->stats_completed_count++;
        t->template_data->stats_completed_criteria_count += stat_cat->completed_criteria_count;
    }
}

// Template "hide_progress" of a goal or stage: leaves its "(3/10)" out when it has a target.
// Off unless the template sets it to true.
static bool parse_hide_progress(cJSON *json_obj) {
    return cJSON_IsTrue(cJSON_GetObjectItem(json_obj, "hide_progress"));
}

/**
 * @brief Parses linked goals and mode from a JSON object into C arrays.
 * Used for stat auto-completion. Allocates linked_goals array with calloc.
 */
static void parse_runtime_linked_goals(cJSON *json_obj, int *out_count, CounterLinkedGoal **out_goals,
                                       LinkedGoalMode *out_mode) {
    *out_count = 0;
    *out_goals = nullptr;
    *out_mode = LINKED_GOAL_AND;

    cJSON *linked_json = cJSON_GetObjectItem(json_obj, "linked_goals");
    if (!linked_json) return;

    int count = cJSON_GetArraySize(linked_json);
    if (count <= 0) return;

    *out_goals = (CounterLinkedGoal *) calloc(count, sizeof(CounterLinkedGoal));
    if (!*out_goals) return;
    *out_count = count;

    int idx = 0;
    cJSON *lg_json;
    cJSON_ArrayForEach(lg_json, linked_json) {
        CounterLinkedGoal *lg = &(*out_goals)[idx];
        cJSON *lr = cJSON_GetObjectItem(lg_json, "root_name");
        cJSON *ls = cJSON_GetObjectItem(lg_json, "stage_id");
        cJSON *lp = cJSON_GetObjectItem(lg_json, "parent_root");
        if (cJSON_IsString(lr)) {
            strncpy(lg->root_name, lr->valuestring, sizeof(lg->root_name) - 1);
            lg->root_name[sizeof(lg->root_name) - 1] = '\0';
        }
        if (cJSON_IsString(ls)) {
            strncpy(lg->stage_id, ls->valuestring, sizeof(lg->stage_id) - 1);
            lg->stage_id[sizeof(lg->stage_id) - 1] = '\0';
        }
        if (cJSON_IsString(lp)) {
            strncpy(lg->parent_root, lp->valuestring, sizeof(lg->parent_root) - 1);
            lg->parent_root[sizeof(lg->parent_root) - 1] = '\0';
        }
        cJSON *lt = cJSON_GetObjectItem(lg_json, "type");
        lg->type = cJSON_IsString(lt) ? linked_goal_type_from_string(lt->valuestring) : LINK_TYPE_ANY;
        idx++;
    }

    cJSON *mode_json = cJSON_GetObjectItem(json_obj, "linked_goal_mode");
    if (cJSON_IsString(mode_json) && strcmp(mode_json->valuestring, "or") == 0) {
        *out_mode = LINKED_GOAL_OR;
    }
}

/**
 * @brief Reads a Calculated Stat ("calculated": true) from a stat or sub-stat template object.
 * Ingredients take their letter from "id"; one without a usable letter gets its position's letter.
 * @return The allocated CalcStat, or nullptr when the stat isn't calculated.
 */
static CalcStat *parse_calc_stat(cJSON *json_obj, const char *owner_root) {
    if (!cJSON_IsTrue(cJSON_GetObjectItem(json_obj, "calculated"))) return nullptr;
    CalcStat *calc = (CalcStat *) calloc(1, sizeof(CalcStat));
    if (!calc) return nullptr;

    calc->allow_negative = cJSON_IsTrue(cJSON_GetObjectItem(json_obj, "allow_negative"));
    cJSON *formula = cJSON_GetObjectItem(json_obj, "formula");
    if (cJSON_IsString(formula)) {
        strncpy(calc->formula, formula->valuestring, sizeof(calc->formula) - 1);
        calc->formula[sizeof(calc->formula) - 1] = '\0';
    }

    int position = 0;
    cJSON *ing_json;
    cJSON_ArrayForEach(ing_json, cJSON_GetObjectItem(json_obj, "ingredients")) {
        int letter = position++;
        cJSON *id = cJSON_GetObjectItem(ing_json, "id");
        if (cJSON_IsString(id) && id->valuestring[0] != '\0') {
            char c = id->valuestring[0];
            if (c >= 'a' && c <= 'z') c = (char) (c - 'a' + 'A');
            if (c >= 'A' && c <= 'Z') letter = c - 'A';
        }
        cJSON *root = cJSON_GetObjectItem(ing_json, "root_name");
        if (letter >= CALC_MAX_INGREDIENTS || !cJSON_IsString(root) || root->valuestring[0] == '\0') continue;
        if (calc->known_mask & (1u << letter)) {
            log_message(LOG_ERROR, "[TRACKER] Calculated stat '%s': ingredient %c is defined twice, ignoring '%s'.\n",
                        owner_root, 'A' + letter, root->valuestring);
            continue;
        }

        CalcIngredient *ing = &calc->ingredients[calc->ingredient_count++];
        ing->letter = letter;
        strncpy(ing->root_name, root->valuestring, sizeof(ing->root_name) - 1);
        ing->root_name[sizeof(ing->root_name) - 1] = '\0';
        const char *slash = strchr(ing->root_name, '/');
        if (slash && (size_t) (slash - ing->root_name) < sizeof(ing->stat_category_key)) {
            size_t len = (size_t) (slash - ing->root_name);
            memcpy(ing->stat_category_key, ing->root_name, len);
            ing->stat_category_key[len] = '\0';
            strncpy(ing->stat_item_key, slash + 1, sizeof(ing->stat_item_key) - 1);
            ing->stat_item_key[sizeof(ing->stat_item_key) - 1] = '\0';
        }
        calc->known_mask |= (1u << letter);
    }

    char err[128];
    if (!calc_formula_check(calc->formula, calc->known_mask, err, sizeof(err))) {
        log_message(LOG_ERROR, "[TRACKER] Calculated stat '%s' has an invalid formula \"%s\": %s. It shows 0.\n",
                    owner_root, calc->formula, err);
    }
    return calc;
}

// HELPER FUNCTION FOR PARSING
/**
 * @brief Parses advancement or stat categories and their criteria from the template, supporting modded advancements/stats.
 * It supports .gif and .png files.
 *
 * @param t A pointer to the Tracker object.
 * @param category_json The JSON object containing the categories.
 * @param lang_json The JSON object containing the language keys.
 * @param categories_array A pointer to an array of TrackableCategory pointers to store the parsed categories.
 * @param count A pointer to an integer to store the number of parsed categories.
 * @param total_criteria_count A pointer to an integer to store the total number of criteria across all categories.
 * @param lang_key_prefix The prefix for language keys. (e.g., "advancement." or "stat.")
 * @param is_stat_category A boolean indicating whether the categories are for stats. False means advancements.
 * @param version The Minecraft version.
 * @param settings A pointer to the AppSettings object.
 */
static void tracker_parse_categories(Tracker *t, cJSON *category_json, cJSON *lang_json,
                                     TrackableCategory ***categories_array,
                                     int *count, int *total_criteria_count, const char *lang_key_prefix,
                                     bool is_stat_category, MC_Version version, const AppSettings *settings) {
    (void) settings;
    if (!category_json) {
        log_message(LOG_INFO, "[TRACKER] tracker_parse_categories: category_json is nullptr\n");

        return;
    }

    *count = 0;
    for (cJSON *i = category_json->child; i != nullptr; i = i->next) (*count)++;
    if (*count == 0) return;

    *categories_array = (TrackableCategory **) calloc(*count, sizeof(TrackableCategory *));
    if (!*categories_array) return;

    cJSON *cat_json = category_json->child;
    int i = 0;
    *total_criteria_count = 0;

    while (cat_json) {
        TrackableCategory *new_cat = (TrackableCategory *) calloc(1, sizeof(TrackableCategory));
        if (!new_cat) {
            cat_json = cat_json->next;
            continue;
        }

        new_cat->alpha = 1.0f;
        new_cat->is_visible_on_overlay = true;
        new_cat->is_hidden = cJSON_IsTrue(cJSON_GetObjectItem(cat_json, "hidden")); // Hide if hidden in template
        new_cat->is_recipe = cJSON_IsTrue(cJSON_GetObjectItem(cat_json, "is_recipe"));
        new_cat->in_2nd_row = cJSON_IsTrue(cJSON_GetObjectItem(cat_json, "in_2nd_row")); // 2nd row of overlay
        new_cat->in_3rd_row = cJSON_IsTrue(cJSON_GetObjectItem(cat_json, "in_3rd_row")); // 3rd row of overlay
        // Multi-stats only: keep the sub-stats out of the overlay's 1st row.
        new_cat->hide_substats_in_row1 = cJSON_IsTrue(cJSON_GetObjectItem(cat_json, "hide_substats_in_row1"));
        // groups_enabled: if explicit in template, use it verbatim; otherwise default-on
        // when any criterion already has a non-empty "group" string (backwards compat for
        // older templates authored before the toggle existed). Resolved after criteria parse.
        {
            cJSON *ge = cJSON_GetObjectItem(cat_json, "groups_enabled");
            new_cat->groups_enabled = cJSON_IsBool(ge) ? cJSON_IsTrue(ge) : false;
        }

        parse_manual_pos(cat_json, "icon_pos", &new_cat->icon_pos);
        parse_manual_pos(cat_json, "text_pos", &new_cat->text_pos);
        parse_manual_pos(cat_json, "progress_pos", &new_cat->progress_pos);

        if (cat_json->string) {
            strncpy(new_cat->root_name, cat_json->string, sizeof(new_cat->root_name) - 1);
            new_cat->root_name[sizeof(new_cat->root_name) - 1] = '\0';
        } else {
            log_message(LOG_ERROR, "[TRACKER] PARSE ERROR: Found a JSON item with a nullptr key. Skipping.\n");
            free(new_cat);
            new_cat = nullptr;
            cat_json = cat_json->next;
            continue;
        }

        char cat_lang_key[256];
        // Correctly generate the parent language key
        if (!is_stat_category) {
            // Transform for advancements
            char temp_root_name[192];
            strncpy(temp_root_name, new_cat->root_name, sizeof(temp_root_name) - 1);
            temp_root_name[sizeof(temp_root_name) - 1] = '\0';
            char *path_part = strchr(temp_root_name, ':');
            if (path_part) *path_part = '.';
            snprintf(cat_lang_key, sizeof(cat_lang_key), "%s%s", lang_key_prefix, temp_root_name);
            for (char *p = cat_lang_key; *p; p++) if (*p == '/') *p = '.';
        } else {
            // Use raw name for stats
            snprintf(cat_lang_key, sizeof(cat_lang_key), "%s%s", lang_key_prefix, new_cat->root_name);
        }

        cJSON *lang_entry = cJSON_GetObjectItem(lang_json, cat_lang_key);
        if (cJSON_IsString(lang_entry)) {
            strncpy(new_cat->display_name, lang_entry->valuestring, sizeof(new_cat->display_name) - 1);
            new_cat->display_name[sizeof(new_cat->display_name) - 1] = '\0';
        } else {
            strncpy(new_cat->display_name, new_cat->root_name, sizeof(new_cat->display_name) - 1);
            new_cat->display_name[sizeof(new_cat->display_name) - 1] = '\0';
        }


        // Determine if this is a "hidden" legacy stat used only for multi-stage goal tracking
        bool is_hidden_legacy_stat = false;
        if (is_stat_category && version <= MC_VERSION_1_6_4) {
            cJSON *criteria_obj_check = cJSON_GetObjectItem(cat_json, "criteria");
            cJSON *target = cJSON_GetObjectItem(cat_json, "target");

            // A stat is hidden if it has no criteria and a target of 0 or not present
            if ((!criteria_obj_check || !criteria_obj_check->child) && (!target || target->valueint == 0)) {
                is_hidden_legacy_stat = true;
            }
        }

        cJSON *icon = cJSON_GetObjectItem(cat_json, "icon");
        // Only load an icon if one is defined AND it's not a hidden legacy stat
        // If hidden legacy stat, don't load icon as it's a mistake in the template file
        if (cJSON_IsString(icon) && !is_hidden_legacy_stat) {
            char full_icon_path[sizeof(new_cat->icon_path)];

            // Put whatever is in "icon" into "resources/icons/"
            snprintf(full_icon_path, sizeof(full_icon_path), "%s/%s", get_icons_base_path(), icon->valuestring);
            strncpy(new_cat->icon_path, full_icon_path, sizeof(new_cat->icon_path) - 1);
            new_cat->icon_path[sizeof(new_cat->icon_path) - 1] = '\0';

            if (strstr(full_icon_path, ".gif")) {
                new_cat->anim_texture = get_animated_texture_from_cache(t->renderer, &t->anim_cache,
                                                                        &t->anim_cache_count, &t->anim_cache_capacity,
                                                                        new_cat->icon_path, SDL_SCALEMODE_NEAREST);
            } else {
                new_cat->texture = get_texture_from_cache(t->renderer, &t->texture_cache, &t->texture_cache_count,
                                                          &t->texture_cache_capacity, new_cat->icon_path,
                                                          SDL_SCALEMODE_NEAREST);
            }
        }

        cJSON *criteria_obj = cJSON_GetObjectItem(cat_json, "criteria");
        if (criteria_obj && criteria_obj->child != nullptr) {
            // CASE B: A "criteria" block exists (for advancements or multi-stats)
            new_cat->is_single_stat_category = false; // Multi-stats regardless of amount of criteria

            for (cJSON *c = criteria_obj->child; c != nullptr; c = c->next) new_cat->criteria_count++;
            if (new_cat->criteria_count > 0) {
                new_cat->criteria = (TrackableItem **) calloc(new_cat->criteria_count, sizeof(TrackableItem *));
                int k = 0;
                for (cJSON *crit_item = criteria_obj->child; crit_item != nullptr; crit_item = crit_item->next) {
                    TrackableItem *new_crit = (TrackableItem *) calloc(1, sizeof(TrackableItem));
                    if (new_crit) {
                        // Initialization for animation state
                        new_crit->alpha = 1.0f;
                        new_crit->is_visible_on_overlay = true;

                        // When hidden is true in template
                        new_crit->is_hidden = cJSON_IsTrue(cJSON_GetObjectItem(crit_item, "hidden"));
                        parse_manual_pos(crit_item, "icon_pos", &new_crit->icon_pos);
                        parse_manual_pos(crit_item, "text_pos", &new_crit->text_pos);
                        new_cat->is_recipe = cJSON_IsTrue(cJSON_GetObjectItem(cat_json, "is_recipe"));

                        strncpy(new_crit->root_name, crit_item->string, sizeof(new_crit->root_name) - 1);
                        new_crit->root_name[sizeof(new_crit->root_name) - 1] = '\0';

                        // Per-advancement criterion group ID (collapses multiple criteria into one progress unit).
                        if (!is_stat_category) {
                            cJSON *crit_group = cJSON_GetObjectItem(crit_item, "group");
                            if (cJSON_IsString(crit_group)) {
                                strncpy(new_crit->group, crit_group->valuestring, sizeof(new_crit->group) - 1);
                                new_crit->group[sizeof(new_crit->group) - 1] = '\0';
                            }
                        }

                        // Sub-stat progress can be positioned independently from its display text
                        if (is_stat_category) {
                            parse_manual_pos(crit_item, "progress_pos", &new_crit->progress_pos);
                        }

                        // Add pre-parsing for multi-criteria stats
                        if (is_stat_category) {
                            const char *slash = strchr(new_crit->root_name, '/');
                            if (slash) {
                                ptrdiff_t len = slash - new_crit->root_name;
                                strncpy(new_crit->stat_category_key, new_crit->root_name, len);
                                new_crit->stat_category_key[len] = '\0';
                                strncpy(new_crit->stat_item_key, slash + 1, sizeof(new_crit->stat_item_key) - 1);
                                new_crit->stat_item_key[sizeof(new_crit->stat_item_key) - 1] = '\0';
                            }
                        }

                        // Read the goal value
                        if (is_stat_category) {
                            cJSON *target = cJSON_GetObjectItem(crit_item, "target");
                            if (cJSON_IsNumber(target)) new_crit->goal = target->valueint;
                            new_crit->hide_progress = parse_hide_progress(crit_item);
                        }
                        char crit_lang_key[256];
                        snprintf(crit_lang_key, sizeof(crit_lang_key), "%s.criteria.%s", cat_lang_key,
                                 new_crit->root_name);
                        cJSON *crit_lang_entry = cJSON_GetObjectItem(lang_json, crit_lang_key);
                        if (cJSON_IsString(crit_lang_entry)) {
                            strncpy(new_crit->display_name, crit_lang_entry->valuestring,
                                    sizeof(new_crit->display_name) - 1);
                            new_crit->display_name[sizeof(new_crit->display_name) - 1] = '\0';
                        } else {
                            strncpy(new_crit->display_name, new_crit->root_name, sizeof(new_crit->display_name) - 1);
                            new_crit->display_name[sizeof(new_crit->display_name) - 1] = '\0';
                        }

                        cJSON *crit_icon = cJSON_GetObjectItem(crit_item, "icon");
                        if (cJSON_IsString(crit_icon) && crit_icon->valuestring[0] != '\0') {
                            char full_crit_icon_path[sizeof(new_crit->icon_path)];
                            snprintf(full_crit_icon_path, sizeof(full_crit_icon_path), "%s/%s",
                                     get_icons_base_path(),
                                     crit_icon->valuestring);
                            strncpy(new_crit->icon_path, full_crit_icon_path, sizeof(new_crit->icon_path) - 1);
                            new_crit->icon_path[sizeof(new_crit->icon_path) - 1] = '\0';

                            if (strstr(full_crit_icon_path, ".gif")) {
                                new_crit->anim_texture = get_animated_texture_from_cache(
                                    t->renderer, &t->anim_cache, &t->anim_cache_count, &t->anim_cache_capacity,
                                    new_crit->icon_path, SDL_SCALEMODE_NEAREST);
                            } else {
                                new_crit->texture = get_texture_from_cache(
                                    t->renderer, &t->texture_cache, &t->texture_cache_count, &t->texture_cache_capacity,
                                    new_crit->icon_path, SDL_SCALEMODE_NEAREST);
                            }
                        }

                        // Parse sub-stat linked goals for auto-completion
                        if (is_stat_category) {
                            parse_runtime_linked_goals(crit_item, &new_crit->linked_goal_count,
                                                       &new_crit->linked_goals, &new_crit->linked_goal_mode);
                            new_crit->calc = parse_calc_stat(crit_item, new_crit->root_name);
                        }

                        new_cat->criteria[k++] = new_crit;
                    }
                }
                // Backwards-compat resolution: when the template author didn't include an
                // explicit "groups_enabled" key but at least one criterion has a non-empty
                // group, treat it as opted-in so legacy templates keep working. An explicit
                // "groups_enabled": false (set above) is always respected.
                if (!is_stat_category && !new_cat->groups_enabled) {
                    cJSON *ge_check = cJSON_GetObjectItem(cat_json, "groups_enabled");
                    if (!cJSON_IsBool(ge_check)) {
                        for (int gi = 0; gi < new_cat->criteria_count; gi++) {
                            if (new_cat->criteria[gi] && new_cat->criteria[gi]->group[0] != '\0') {
                                new_cat->groups_enabled = true;
                                break;
                            }
                        }
                    }
                }
                // With grouping active, only the first member of each group is displayed; the
                // rest are marked so every criteria listing (map, overlay, compact stack) skips them.
                if (!is_stat_category && new_cat->groups_enabled) {
                    for (int gi = 0; gi < new_cat->criteria_count; gi++) {
                        TrackableItem *gc = new_cat->criteria[gi];
                        if (!gc || gc->group[0] == '\0') continue;
                        for (int gj = 0; gj < gi; gj++) {
                            if (new_cat->criteria[gj] && strcmp(new_cat->criteria[gj]->group, gc->group) == 0) {
                                gc->hidden_by_group = true;
                                break;
                            }
                        }
                    }
                }
                // Group-collapse the progress denominator for advancements; stats keep raw count.
                new_cat->criteria_progress_total = is_stat_category
                                                       ? new_cat->criteria_count
                                                       : tracker_compute_progress_total(new_cat);
                *total_criteria_count += new_cat->criteria_progress_total;
            }
        } else if (is_stat_category && !criteria_obj) {
            // CASE A: It's a stat defined WITHOUT a "criteria" block (a true single-stat)
            new_cat->is_single_stat_category = true;
            new_cat->criteria_count = 1;
            new_cat->criteria_progress_total = 1;
            *total_criteria_count += 1;
            new_cat->criteria = (TrackableItem **) calloc(new_cat->criteria_count, sizeof(TrackableItem *));
            if (new_cat->criteria_count) {
                TrackableItem *the_criterion = (TrackableItem *) calloc(1, sizeof(TrackableItem));
                if (the_criterion) {
                    // This single criterion inherits properties from its parent category
                    cJSON *crit_root_name_json = cJSON_GetObjectItem(cat_json, "root_name");
                    if (cJSON_IsString(crit_root_name_json)) {
                        strncpy(the_criterion->root_name, crit_root_name_json->valuestring,
                                sizeof(the_criterion->root_name) - 1);
                        the_criterion->root_name[sizeof(the_criterion->root_name) - 1] = '\0';

                        // Pre-parse stat keys
                        const char *slash = strchr(the_criterion->root_name, '/');
                        if (slash) {
                            ptrdiff_t len = slash - the_criterion->root_name;
                            strncpy(the_criterion->stat_category_key, the_criterion->root_name, len);
                            the_criterion->stat_category_key[len] = '\0';
                            strncpy(the_criterion->stat_item_key, slash + 1, sizeof(the_criterion->stat_item_key) - 1);
                            the_criterion->stat_item_key[sizeof(the_criterion->stat_item_key) - 1] = '\0';
                        }
                    }

                    strncpy(the_criterion->display_name, new_cat->display_name,
                            sizeof(the_criterion->display_name) - 1);
                    the_criterion->display_name[sizeof(the_criterion->display_name) - 1] = '\0';
                    strncpy(the_criterion->icon_path, new_cat->icon_path, sizeof(the_criterion->icon_path) - 1);
                    the_criterion->icon_path[sizeof(the_criterion->icon_path) - 1] = '\0';
                    the_criterion->is_shared = true; // Mark for overlay indicator

                    the_criterion->icon_pos = new_cat->icon_pos;
                    the_criterion->text_pos = new_cat->text_pos;

                    cJSON *target = cJSON_GetObjectItem(cat_json, "target");
                    if (cJSON_IsNumber(target)) the_criterion->goal = target->valueint;
                    the_criterion->hide_progress = parse_hide_progress(cat_json);
                    the_criterion->calc = parse_calc_stat(cat_json, new_cat->root_name);

                    new_cat->criteria[0] = the_criterion;
                }
            }
        }

        // Parse stat category linked goals for auto-completion
        if (is_stat_category) {
            parse_runtime_linked_goals(cat_json, &new_cat->linked_goal_count,
                                       &new_cat->linked_goals, &new_cat->linked_goal_mode);
        }

        // A post-run statistic only ever shows raw values: whatever a hand-edited template says, every
        // criterion counts up without a target and nothing can auto-complete it.
        if (is_stat_category && cJSON_IsTrue(cJSON_GetObjectItem(cat_json, "post_run_stat"))) {
            new_cat->is_post_run = true;
            new_cat->in_3rd_row = false;
            free(new_cat->linked_goals);
            new_cat->linked_goals = nullptr;
            new_cat->linked_goal_count = 0;
            for (int pc = 0; pc < new_cat->criteria_count; pc++) {
                TrackableItem *pcrit = new_cat->criteria[pc];
                if (!pcrit) continue;
                pcrit->goal = -1;
                pcrit->hide_progress = false;
                free(pcrit->linked_goals);
                pcrit->linked_goals = nullptr;
                pcrit->linked_goal_count = 0;
            }
        }

        // Implicitly, if criteria_obj exists but is empty, we do nothing.
        // This correctly leaves criteria_count at 0, making it a "simple" category.
        (*categories_array)[i++] = new_cat;
        cat_json = cat_json->next;
    }
}

// FNV-1a 64-bit hashing algorithm to hash file contents
static uint64_t compute_file_hash(const char *path) {
    if (!path || path[0] == '\0') return 0;

    // --- TODO: DEBUG PRINT ---
    // If you see this spamming in the console, your cache is being reset repeatedly.
    // log_message(LOG_INFO, "[DEBUG - TRACKER - FILE HASHING] Reading file from disk: %s\n", path);
    // ----------------------------

    FILE *f = fopen(path, "rb");
    if (!f) return 0; // If file can't be read, treat as unique/empty

    uint64_t hash = 0xcbf29ce484222325ULL;
    int c;

    // Read file byte by byte (sufficient for small icons)
    // For larger files, a buffer approach would be faster, but icons are tiny.
    while ((c = fgetc(f)) != EOF) {
        hash ^= (unsigned char) c;
        hash *= 0x100000001b3ULL;
    }

    fclose(f);
    return hash;
}

// Helper for counting based on Hash instead of Path
// One entry per (criterion icon, parent icon) pair: summing the counts of every entry with the same
// icon hash gives how often the icon is used at all, a single entry how often it sits under a parent
// with that exact icon (where the shared icon would look identical).
typedef struct {
    uint64_t hash;
    uint64_t parent_hash;
    int count;
} IconHashCounter;

/**
 * @brief Helper to find a hash in the texture cache (Static or Animated) or compute it if missing.
 */
static uint64_t get_image_hash_optimized(Tracker *t, const char *path) {
    if (!path || path[0] == '\0') return 0;

    // 1. Try to find it in the STATIC cache first (Fast RAM lookup)
    for (int i = 0; i < t->texture_cache_count; i++) {
        if (strcmp(t->texture_cache[i].path, path) == 0) {
            return t->texture_cache[i].file_hash;
        }
    }

    // 2. Try to find it in the ANIMATED cache (Fast RAM lookup)
    for (int i = 0; i < t->anim_cache_count; i++) {
        if (strcmp(t->anim_cache[i].path, path) == 0) {
            return t->anim_cache[i].file_hash;
        }
    }

    // 3. If not in any cache, read from disk (Slow, but should rarely happen now)
    return compute_file_hash(path);
}

// Helper function to process and count all sub-items from a list of categories based on image HASH
static int count_all_icon_hashes(Tracker *t, IconHashCounter **counts, int capacity, int current_unique_count,
                                 TrackableCategory **categories, int cat_count) {
    if (!categories) return current_unique_count;

    for (int i = 0; i < cat_count; i++) {
        if (categories[i]->is_single_stat_category || categories[i]->is_post_run) continue;

        // If the parent category is hidden, children should not contribute to shared count (not visible)
        if (categories[i]->is_hidden) continue;

        // The parent's icon hash tells whether the shared icon would differ between the sharers
        if (categories[i]->icon_hash == 0 && categories[i]->icon_path[0] != '\0') {
            categories[i]->icon_hash = get_image_hash_optimized(t, categories[i]->icon_path);
        }
        const uint64_t parent_hash = categories[i]->icon_hash;

        for (int j = 0; j < categories[i]->criteria_count; j++) {
            TrackableItem *crit = categories[i]->criteria[j];

            if (crit->is_hidden || crit->icon_path[0] == '\0') continue;

            // Only calculate the hash if we haven't done it yet (Lazy Loading)
            if (crit->icon_hash == 0) {
                crit->icon_hash = get_image_hash_optimized(t, crit->icon_path);
            }

            if (crit->icon_hash == 0) continue;

            bool found = false;
            for (int k = 0; k < current_unique_count; k++) {
                if ((*counts)[k].hash == crit->icon_hash && (*counts)[k].parent_hash == parent_hash) {
                    (*counts)[k].count++;
                    found = true;
                    break;
                }
            }

            if (!found && current_unique_count < capacity) {
                (*counts)[current_unique_count].hash = crit->icon_hash;
                (*counts)[current_unique_count].parent_hash = parent_hash;
                (*counts)[current_unique_count].count = 1;
                current_unique_count++;
            }
        }
    }
    return current_unique_count;
}

// Helper function to flag the items (With Caching)
static void flag_shared_icons_by_hash(IconHashCounter *counts, int unique_count, TrackableCategory **categories,
                                      int cat_count) {
    if (!categories) return;

    for (int i = 0; i < cat_count; i++) {
        if (categories[i]->is_single_stat_category || categories[i]->is_post_run) continue;

        // Skip processing hidden parents here as well, children are also hidden
        if (categories[i]->is_hidden) continue;

        for (int j = 0; j < categories[i]->criteria_count; j++) {
            TrackableItem *crit = categories[i]->criteria[j];
            crit->is_shared = false;
            crit->is_shared_same_parent = false;

            if (crit->is_hidden || crit->icon_path[0] == '\0' || crit->icon_hash == 0) continue;

            int total_uses = 0;
            int same_parent_uses = 0;
            for (int k = 0; k < unique_count; k++) {
                // Compare RAM integers instead of reading files
                if (counts[k].hash != crit->icon_hash) continue;
                total_uses += counts[k].count;
                if (counts[k].parent_hash == categories[i]->icon_hash) same_parent_uses = counts[k].count;
            }
            crit->is_shared = total_uses > 1;
            // Another criterion with the same icon under a parent with the same icon (the same goal or
            // a look-alike one): the shared icon would be identical on both, so it is only drawn when
            // the user opts to keep it.
            crit->is_shared_same_parent = same_parent_uses > 1;
        }
    }
}

/**
 * @brief Detects criteria that share the same image content (Hash) across multiple advancements or stats.
 *
 * This function iterates through all parsed advancements or stats and their criteria.
 * It computes a hash of the image file. If distinct criteria point to images with
 * identical binary content (even if file paths differ), 'is_shared' is set to true.
 *
 * @param t The Tracker struct.
 */
static void tracker_detect_shared_icons(Tracker *t, const AppSettings *settings) {
    (void) settings;
    int total_criteria = t->template_data->total_criteria_count + t->template_data->stat_total_criteria_count;
    if (total_criteria == 0) return;

    IconHashCounter *counts = (IconHashCounter *) calloc(total_criteria, sizeof(IconHashCounter));
    if (!counts) return;

    int unique_count = 0;

    // 1. Count occurrences (Pass 't' to use the cache)
    unique_count = count_all_icon_hashes(t, &counts, total_criteria, unique_count, t->template_data->advancements,
                                         t->template_data->advancement_count);
    unique_count = count_all_icon_hashes(t, &counts, total_criteria, unique_count, t->template_data->stats,
                                         t->template_data->stat_count);

    // 2. Flag items
    flag_shared_icons_by_hash(counts, unique_count, t->template_data->advancements,
                              t->template_data->advancement_count);
    flag_shared_icons_by_hash(counts, unique_count, t->template_data->stats, t->template_data->stat_count);

    free(counts);
    counts = nullptr;
    log_message(LOG_INFO, "[TRACKER] Shared icon detection (Hash-based) complete.\n");
}


/**
 * @brief Parses a cJSON array of simple trackable items (like unlocks or custom goals) into an array of TrackableItem structs.
 *
 * This function iterates through a JSON array, allocating and populating a TrackableItem for each entry.
 * It extracts the root name, icon path, and goal value from the template and looks up the display name in the language file.
 * The language file uses "unlock." and "custom." prefixes now as well.
 * It supports .gif and .png files.
 *
 *  @param t Pointer to the Tracker struct.
 * @param category_json The cJSON array for the "stats" or "unlocks" key from the template file.
 * @param lang_json The cJSON object from the language file to look up display names.
 * @param items_array A pointer to the array of TrackableItem pointers to be populated.
 * @param count A pointer to an integer that will store the number of items parsed.
 * @param lang_key_prefix The prefix to use when looking up display names in the language file.
 * @param settings Pointer to the AppSettings struct.
 */
static void tracker_parse_simple_trackables(Tracker *t, cJSON *category_json, cJSON *lang_json,
                                            TrackableItem ***items_array,
                                            int *count, const char *lang_key_prefix, const AppSettings *settings,
                                            bool parse_linked) {
    (void) settings;
    (void) t;
    if (!category_json) {
        log_message(LOG_INFO, "[TRACKER] tracker_parse_simple_trackables: category_json is nullptr\n");

        return;
    }
    *count = cJSON_GetArraySize(category_json);
    if (*count == 0) {
        log_message(LOG_INFO, "[TRACKER] tracker_parse_simple_trackables: No items found\n");

        return;
    }

    *items_array = (TrackableItem **) calloc(*count, sizeof(TrackableItem *));
    if (!*items_array) return;

    cJSON *item_json = nullptr;
    int i = 0;
    cJSON_ArrayForEach(item_json, category_json) {
        TrackableItem *new_item = (TrackableItem *) calloc(1, sizeof(TrackableItem));
        if (new_item) {
            new_item->alpha = 1.0f;
            new_item->is_visible_on_overlay = true;

            // When hidden is true in template
            new_item->is_hidden = cJSON_IsTrue(cJSON_GetObjectItem(item_json, "hidden"));
            new_item->in_2nd_row = cJSON_IsTrue(cJSON_GetObjectItem(item_json, "in_2nd_row")); // 2nd row of overlay
            new_item->in_3rd_row = cJSON_IsTrue(cJSON_GetObjectItem(item_json, "in_3rd_row")); // 3rd row of overlay

            parse_manual_pos(item_json, "icon_pos", &new_item->icon_pos);
            parse_manual_pos(item_json, "text_pos", &new_item->text_pos);
            parse_manual_pos(item_json, "progress_pos", &new_item->progress_pos); // Only for custom goals

            cJSON *root_name_json = cJSON_GetObjectItem(item_json, "root_name");
            if (cJSON_IsString(root_name_json)) {
                strncpy(new_item->root_name, root_name_json->valuestring, sizeof(new_item->root_name) - 1);
                new_item->root_name[sizeof(new_item->root_name) - 1] = '\0';
            } else {
                // Skip this item if it has no root_name
                free(new_item);
                new_item = nullptr;
                continue;
            }

            // Conthe full language key with the prefix (for "stat." or "unlock.")
            char lang_key[256];
            snprintf(lang_key, sizeof(lang_key), "%s%s", lang_key_prefix, new_item->root_name);

            // Get display name from lang file using the new kay
            cJSON *lang_entry = cJSON_GetObjectItem(lang_json, lang_key);
            if (cJSON_IsString(lang_entry)) {
                // If string copy value as display name otherwise root name
                strncpy(new_item->display_name, lang_entry->valuestring, sizeof(new_item->display_name) - 1);
                new_item->display_name[sizeof(new_item->display_name) - 1] = '\0';
            } else {
                strncpy(new_item->display_name, new_item->root_name, sizeof(new_item->display_name) - 1);
                new_item->display_name[sizeof(new_item->display_name) - 1] = '\0';
            }

            // Get other properties from the template
            cJSON *icon = cJSON_GetObjectItem(item_json, "icon");
            if (cJSON_IsString(icon)) {
                // Append "icon" to "resources/icons/"
                char full_icon_path[sizeof(new_item->icon_path)];
                snprintf(full_icon_path, sizeof(full_icon_path), "%s/%s", get_icons_base_path(),
                         icon->valuestring);
                strncpy(new_item->icon_path, full_icon_path, sizeof(new_item->icon_path) - 1);
                new_item->icon_path[sizeof(new_item->icon_path) - 1] = '\0';

                if (strstr(full_icon_path, ".gif")) {
                    new_item->anim_texture = get_animated_texture_from_cache(
                        t->renderer, &t->anim_cache, &t->anim_cache_count, &t->anim_cache_capacity, new_item->icon_path,
                        SDL_SCALEMODE_NEAREST);
                } else {
                    new_item->texture = get_texture_from_cache(t->renderer, &t->texture_cache, &t->texture_cache_count,
                                                               &t->texture_cache_capacity, new_item->icon_path,
                                                               SDL_SCALEMODE_NEAREST);
                }
            }

            cJSON *target = cJSON_GetObjectItem(item_json, "target");
            if (cJSON_IsNumber(target)) {
                new_item->goal = target->valueint;
            }
            new_item->hide_progress = parse_hide_progress(item_json);

            // Parse linked goals for manual custom goals (goal <= 0)
            if (parse_linked && new_item->goal <= 0) {
                parse_runtime_linked_goals(item_json, &new_item->linked_goal_count,
                                           &new_item->linked_goals, &new_item->linked_goal_mode);
            }

            (*items_array)[i++] = new_item;
        }
    }
}

/**
 * @brief Parses the "multi_stage_goals" from the template JSON file.
 *
 * This function reads the multi_stage_goals array from the template, creating a
 * MultiStageGoal for each entry and parsing its corresponding sequence of sub-goal stages.
 * It supports .gif and .png files.
 *
 *@param t Pointer to the Tracker struct.
 * @param goals_json The cJSON object for the "multi_stage_goals" key from the template file.
 * @param lang_json The cJSON object from the language file (not used here but kept for consistency).
 * @param goals_array A pointer to the array of MultiStageGoal pointers to be populated.
 * @param count A pointer to an integer that will store the number of goals parsed.
 * @param settings Pointer to the AppSettings struct.
 */
static void tracker_parse_multi_stage_goals(Tracker *t, cJSON *goals_json, cJSON *lang_json,
                                            MultiStageGoal ***goals_array,
                                            int *count, const AppSettings *settings) {
    (void) t;
    (void) lang_json;
    (void) settings;
    if (!goals_json) {
        log_message(LOG_INFO, "[TRACKER] tracker_parse_multi_stage_goals: goals_json is nullptr\n");

        *count = 0;
        // goals_array = nullptr;
        return;
    }

    *count = cJSON_GetArraySize(goals_json);
    if (*count == 0) {
        log_message(LOG_INFO, "[TRACKER] tracker_parse_multi_stage_goals: No goals found\n");

        // goals_array = nullptr;
        return;
    }

    *goals_array = (MultiStageGoal **) calloc(*count, sizeof(MultiStageGoal *));
    if (!*goals_array) {
        log_message(LOG_ERROR, "[TRACKER] Failed to allocate memory for MultiStageGoal array.\n");
        *count = 0;
        return;
    }

    cJSON *goal_item_json = nullptr;
    int i = 0;
    cJSON_ArrayForEach(goal_item_json, goals_json) {
        // Iterate through each goal
        MultiStageGoal *new_goal = (MultiStageGoal *) calloc(1, sizeof(MultiStageGoal));
        if (!new_goal) continue;

        // Initialization for animation state
        new_goal->alpha = 1.0f;
        new_goal->is_visible_on_overlay = true;

        // Hide when hidden is true in template
        new_goal->is_hidden = cJSON_IsTrue(cJSON_GetObjectItem(goal_item_json, "hidden"));
        new_goal->in_2nd_row = cJSON_IsTrue(cJSON_GetObjectItem(goal_item_json, "in_2nd_row")); // 2nd row of overlay

        parse_manual_pos(goal_item_json, "icon_pos", &new_goal->icon_pos);
        parse_manual_pos(goal_item_json, "text_pos", &new_goal->text_pos);
        parse_manual_pos(goal_item_json, "progress_pos", &new_goal->progress_pos);

        // Parse root_name and icon
        cJSON *root_name = cJSON_GetObjectItem(goal_item_json, "root_name");
        cJSON *icon = cJSON_GetObjectItem(goal_item_json, "icon");

        if (cJSON_IsString(root_name)) {
            strncpy(new_goal->root_name, root_name->valuestring, sizeof(new_goal->root_name) - 1);
            new_goal->root_name[sizeof(new_goal->root_name) - 1] = '\0';
        }
        if (cJSON_IsString(icon)) {
            char full_icon_path[sizeof(new_goal->icon_path)];
            snprintf(full_icon_path, sizeof(full_icon_path), "%s/%s", get_icons_base_path(), icon->valuestring);
            strncpy(new_goal->icon_path, full_icon_path, sizeof(new_goal->icon_path) - 1);
            new_goal->icon_path[sizeof(new_goal->icon_path) - 1] = '\0';

            if (strstr(full_icon_path, ".gif")) {
                new_goal->anim_texture = get_animated_texture_from_cache(
                    t->renderer, &t->anim_cache, &t->anim_cache_count, &t->anim_cache_capacity, new_goal->icon_path,
                    SDL_SCALEMODE_NEAREST);
            } else {
                new_goal->texture = get_texture_from_cache(t->renderer, &t->texture_cache, &t->texture_cache_count,
                                                           &t->texture_cache_capacity, new_goal->icon_path,
                                                           SDL_SCALEMODE_NEAREST);
            }
        }

        // Parse use_stage_icons flag
        new_goal->use_stage_icons = cJSON_IsTrue(cJSON_GetObjectItem(goal_item_json, "use_stage_icons"));

        // "multi_stage_goal.<root_name>.display_name"
        // Look up display name from lang file
        char goal_lang_key[256];
        snprintf(goal_lang_key, sizeof(goal_lang_key), "multi_stage_goal.%s.display_name", new_goal->root_name);
        cJSON *goal_lang_entry = cJSON_GetObjectItem(lang_json, goal_lang_key);

        // If the display name is not found in the lang file, use the root name
        if (cJSON_IsString(goal_lang_entry)) {
            strncpy(new_goal->display_name, goal_lang_entry->valuestring, sizeof(new_goal->display_name) - 1);
            new_goal->display_name[sizeof(new_goal->display_name) - 1] = '\0';
        } else {
            strncpy(new_goal->display_name, new_goal->root_name, sizeof(new_goal->display_name) - 1);
            new_goal->display_name[sizeof(new_goal->display_name) - 1] = '\0';
        }

        // Parse stages
        cJSON *stages_json = cJSON_GetObjectItem(goal_item_json, "stages");
        new_goal->stage_count = cJSON_GetArraySize(stages_json);
        if (new_goal->stage_count > 0) {
            // Allocate memory for the stages array
            new_goal->stages = (SubGoal **) calloc(new_goal->stage_count, sizeof(SubGoal *));
            if (!new_goal->stages) {
                free(new_goal);
                new_goal = nullptr;
                continue;
            }

            cJSON *stage_item_json = nullptr;
            int j = 0;
            cJSON_ArrayForEach(stage_item_json, stages_json) {
                SubGoal *new_stage = (SubGoal *) calloc(1, sizeof(SubGoal));
                if (!new_stage) continue;

                // parse stage_id and other properties
                cJSON *text = cJSON_GetObjectItem(stage_item_json, "display_text");
                cJSON *stage_id = cJSON_GetObjectItem(stage_item_json, "stage_id");
                cJSON *type = cJSON_GetObjectItem(stage_item_json, "type");
                cJSON *parent_adv = cJSON_GetObjectItem(stage_item_json, "parent_advancement");
                cJSON *root = cJSON_GetObjectItem(stage_item_json, "root_name");
                cJSON *target_val = cJSON_GetObjectItem(stage_item_json, "target");


                if (cJSON_IsString(text)) {
                    strncpy(new_stage->display_text, text->valuestring, sizeof(new_stage->display_text) - 1);
                    new_stage->display_text[sizeof(new_stage->display_text) - 1] = '\0';
                }
                if (cJSON_IsString(stage_id)) {
                    strncpy(new_stage->stage_id, stage_id->valuestring, sizeof(new_stage->stage_id) - 1);
                    new_stage->stage_id[sizeof(new_stage->stage_id) - 1] = '\0';
                }
                if (cJSON_IsString(parent_adv)) {
                    strncpy(new_stage->parent_advancement, parent_adv->valuestring,
                            sizeof(new_stage->parent_advancement) - 1);
                    new_stage->parent_advancement[sizeof(new_stage->parent_advancement) - 1] = '\0';
                }
                if (cJSON_IsString(root)) {
                    strncpy(new_stage->root_name, root->valuestring, sizeof(new_stage->root_name) - 1);
                    new_stage->root_name[sizeof(new_stage->root_name) - 1] = '\0';
                }
                if (cJSON_IsNumber(target_val)) new_stage->required_progress = target_val->valueint; // This is a number
                new_stage->hide_progress = parse_hide_progress(stage_item_json);

                // Look up stage display name from lang file
                char stage_lang_key[256];
                snprintf(stage_lang_key, sizeof(stage_lang_key), "multi_stage_goal.%s.stage.%s", new_goal->root_name,
                         new_stage->stage_id);
                cJSON *stage_lang_entry = cJSON_GetObjectItem(lang_json, stage_lang_key);
                // take stage key and search in lang file

                char group_lang_key[300];
                snprintf(group_lang_key, sizeof(group_lang_key), "%s.group", stage_lang_key);
                cJSON *group_lang_entry = cJSON_GetObjectItem(lang_json, group_lang_key);
                if (cJSON_IsString(group_lang_entry)) {
                    strncpy(new_stage->group_text, group_lang_entry->valuestring, sizeof(new_stage->group_text) - 1);
                    new_stage->group_text[sizeof(new_stage->group_text) - 1] = '\0';
                }

                // If the display name is not found in the lang file, use the stage ID
                if (cJSON_IsString(stage_lang_entry)) {
                    strncpy(new_stage->display_text, stage_lang_entry->valuestring,
                            sizeof(new_stage->display_text) - 1);
                    new_stage->display_text[sizeof(new_stage->display_text) - 1] = '\0';
                } else {
                    strncpy(new_stage->display_text, new_stage->stage_id,
                            sizeof(new_stage->display_text) - 1); // Fallback
                    new_stage->display_text[sizeof(new_stage->display_text) - 1] = '\0';
                }

                // Parse type
                if (cJSON_IsString(type)) {
                    if (strcmp(type->valuestring, "stat") == 0) new_stage->type = SUBGOAL_STAT;
                    else if (strcmp(type->valuestring, "advancement") == 0) new_stage->type = SUBGOAL_ADVANCEMENT;
                    else if (strcmp(type->valuestring, "unlock") == 0) new_stage->type = SUBGOAL_UNLOCK;
                    else if (strcmp(type->valuestring, "criterion") == 0) new_stage->type = SUBGOAL_CRITERION;
                    else new_stage->type = SUBGOAL_MANUAL; // "final" maps to manual/unused
                }

                // Parse Per-Stage Icon if enabled
                if (new_goal->use_stage_icons) {
                    cJSON *stage_icon = cJSON_GetObjectItem(stage_item_json, "icon");
                    if (cJSON_IsString(stage_icon)) {
                        char full_icon_path[sizeof(new_stage->icon_path)];
                        snprintf(full_icon_path, sizeof(full_icon_path), "%s/%s", get_icons_base_path(),
                                 stage_icon->valuestring);
                        strncpy(new_stage->icon_path, full_icon_path, sizeof(new_stage->icon_path) - 1);
                        new_stage->icon_path[sizeof(new_stage->icon_path) - 1] = '\0';

                        if (strstr(full_icon_path, ".gif")) {
                            new_stage->anim_texture = get_animated_texture_from_cache(
                                t->renderer, &t->anim_cache, &t->anim_cache_count, &t->anim_cache_capacity,
                                new_stage->icon_path,
                                SDL_SCALEMODE_NEAREST);
                        } else {
                            new_stage->texture = get_texture_from_cache(t->renderer, &t->texture_cache,
                                                                        &t->texture_cache_count,
                                                                        &t->texture_cache_capacity,
                                                                        new_stage->icon_path,
                                                                        SDL_SCALEMODE_NEAREST);
                        }
                    }
                }
                // A "mirror_goal" object turns the stage into a mirror of that goal, whatever trigger
                // type the template kept for it. The mirrored goal becomes the stage's only linked
                // goal, so every path that resolves linked goals completes the stage from it.
                cJSON *mirror_json = cJSON_GetObjectItem(stage_item_json, "mirror_goal");
                cJSON *mirror_root = mirror_json ? cJSON_GetObjectItem(mirror_json, "root_name") : nullptr;
                bool is_mirror = cJSON_IsString(mirror_root) && mirror_root->valuestring[0] != '\0';

                if (is_mirror) {
                    new_stage->type = SUBGOAL_MIRROR;
                    CounterLinkedGoal *mt = &new_stage->mirror_target;
                    strncpy(mt->root_name, mirror_root->valuestring, sizeof(mt->root_name) - 1);
                    mt->root_name[sizeof(mt->root_name) - 1] = '\0';
                    cJSON *ms = cJSON_GetObjectItem(mirror_json, "stage_id");
                    if (cJSON_IsString(ms)) {
                        strncpy(mt->stage_id, ms->valuestring, sizeof(mt->stage_id) - 1);
                        mt->stage_id[sizeof(mt->stage_id) - 1] = '\0';
                    }
                    cJSON *mp = cJSON_GetObjectItem(mirror_json, "parent_root");
                    if (cJSON_IsString(mp)) {
                        strncpy(mt->parent_root, mp->valuestring, sizeof(mt->parent_root) - 1);
                        mt->parent_root[sizeof(mt->parent_root) - 1] = '\0';
                    }
                    cJSON *mtype = cJSON_GetObjectItem(mirror_json, "type");
                    mt->type = cJSON_IsString(mtype) ? linked_goal_type_from_string(mtype->valuestring) : LINK_TYPE_ANY;

                    new_stage->linked_goals = (CounterLinkedGoal *) calloc(1, sizeof(CounterLinkedGoal));
                    if (new_stage->linked_goals) {
                        new_stage->linked_goals[0] = *mt;
                        new_stage->linked_goal_count = 1;
                    }
                    new_stage->linked_goal_mode = LINKED_GOAL_AND;
                } else if (new_stage->type != SUBGOAL_MANUAL) {
                    // Parse stage linked goals for auto-completion (non-final stages)
                    parse_runtime_linked_goals(stage_item_json, &new_stage->linked_goal_count,
                                               &new_stage->linked_goals, &new_stage->linked_goal_mode);
                }

                // Parse "complete with next stage" auto-completion flag (non-final stages). It says
                // nothing about how a stage is triggered, so it applies to a mirror stage as well.
                cJSON *complete_with_next = cJSON_GetObjectItem(stage_item_json, "complete_with_next");
                new_stage->complete_with_next = cJSON_IsTrue(complete_with_next);
                new_stage->any_order_with_next = cJSON_IsTrue(cJSON_GetObjectItem(stage_item_json, "any_order_with_next"));

                // Stat stages can count from the value held when the stage was reached (see SubGoal).
                new_stage->count_from_stage = (new_stage->type == SUBGOAL_STAT) &&
                                              cJSON_IsTrue(cJSON_GetObjectItem(stage_item_json, "count_from_stage"));

                // Add the stage to the goal
                new_goal->stages[j++] = new_stage;
            }
        }
        // Add the goal to the array
        (*goals_array)[i++] = new_goal;
    }
}


/**
 * @brief Parses counter goals from the template file.
 * Counter goals track how many of a set of linked goals are completed.
 */
static void tracker_parse_counter_goals(Tracker *t, cJSON *counters_json, cJSON *lang_json,
                                        CounterGoal ***goals_array, int *count,
                                        const AppSettings *settings) {
    (void) settings;
    if (!counters_json) {
        *count = 0;
        return;
    }

    *count = cJSON_GetArraySize(counters_json);
    if (*count == 0) return;

    *goals_array = (CounterGoal **) calloc(*count, sizeof(CounterGoal *));
    if (!*goals_array) {
        log_message(LOG_ERROR, "[TRACKER] Failed to allocate memory for CounterGoal array.\n");
        *count = 0;
        return;
    }

    cJSON *goal_item_json = nullptr;
    int i = 0;
    cJSON_ArrayForEach(goal_item_json, counters_json) {
        CounterGoal *new_goal = (CounterGoal *) calloc(1, sizeof(CounterGoal));
        if (!new_goal) continue;

        new_goal->alpha = 1.0f;
        new_goal->is_visible_on_overlay = true;

        new_goal->is_hidden = cJSON_IsTrue(cJSON_GetObjectItem(goal_item_json, "hidden"));
        new_goal->in_2nd_row = cJSON_IsTrue(cJSON_GetObjectItem(goal_item_json, "in_2nd_row"));

        parse_manual_pos(goal_item_json, "icon_pos", &new_goal->icon_pos);
        parse_manual_pos(goal_item_json, "text_pos", &new_goal->text_pos);
        parse_manual_pos(goal_item_json, "progress_pos", &new_goal->progress_pos);

        cJSON *root_name = cJSON_GetObjectItem(goal_item_json, "root_name");
        cJSON *icon = cJSON_GetObjectItem(goal_item_json, "icon");

        if (cJSON_IsString(root_name)) {
            strncpy(new_goal->root_name, root_name->valuestring, sizeof(new_goal->root_name) - 1);
            new_goal->root_name[sizeof(new_goal->root_name) - 1] = '\0';
        }
        if (cJSON_IsString(icon)) {
            char full_icon_path[sizeof(new_goal->icon_path)];
            snprintf(full_icon_path, sizeof(full_icon_path), "%s/%s", get_icons_base_path(), icon->valuestring);
            strncpy(new_goal->icon_path, full_icon_path, sizeof(new_goal->icon_path) - 1);
            new_goal->icon_path[sizeof(new_goal->icon_path) - 1] = '\0';

            if (strstr(full_icon_path, ".gif")) {
                new_goal->anim_texture = get_animated_texture_from_cache(
                    t->renderer, &t->anim_cache, &t->anim_cache_count, &t->anim_cache_capacity, new_goal->icon_path,
                    SDL_SCALEMODE_NEAREST);
            } else {
                new_goal->texture = get_texture_from_cache(t->renderer, &t->texture_cache, &t->texture_cache_count,
                                                           &t->texture_cache_capacity, new_goal->icon_path,
                                                           SDL_SCALEMODE_NEAREST);
            }
        }

        // Look up display name from lang file: "counter.<root_name>"
        char goal_lang_key[256];
        snprintf(goal_lang_key, sizeof(goal_lang_key), "counter.%s", new_goal->root_name);
        cJSON *goal_lang_entry = cJSON_GetObjectItem(lang_json, goal_lang_key);
        if (cJSON_IsString(goal_lang_entry)) {
            strncpy(new_goal->display_name, goal_lang_entry->valuestring, sizeof(new_goal->display_name) - 1);
            new_goal->display_name[sizeof(new_goal->display_name) - 1] = '\0';
        } else {
            strncpy(new_goal->display_name, new_goal->root_name, sizeof(new_goal->display_name) - 1);
            new_goal->display_name[sizeof(new_goal->display_name) - 1] = '\0';
        }

        // Parse linked goals
        cJSON *linked_json = cJSON_GetObjectItem(goal_item_json, "linked_goals");
        int linked_count = cJSON_GetArraySize(linked_json);
        if (linked_count > 0) {
            new_goal->linked_goals = (CounterLinkedGoal *) calloc(linked_count, sizeof(CounterLinkedGoal));
            if (new_goal->linked_goals) {
                new_goal->linked_goal_count = linked_count;
                cJSON *link_json = nullptr;
                int li = 0;
                cJSON_ArrayForEach(link_json, linked_json) {
                    CounterLinkedGoal *lg = &new_goal->linked_goals[li];
                    cJSON *lr = cJSON_GetObjectItem(link_json, "root_name");
                    cJSON *ls = cJSON_GetObjectItem(link_json, "stage_id");
                    cJSON *lp = cJSON_GetObjectItem(link_json, "parent_root");
                    if (cJSON_IsString(lr)) {
                        strncpy(lg->root_name, lr->valuestring, sizeof(lg->root_name) - 1);
                        lg->root_name[sizeof(lg->root_name) - 1] = '\0';
                    }
                    if (cJSON_IsString(ls)) {
                        strncpy(lg->stage_id, ls->valuestring, sizeof(lg->stage_id) - 1);
                        lg->stage_id[sizeof(lg->stage_id) - 1] = '\0';
                    }
                    if (cJSON_IsString(lp)) {
                        strncpy(lg->parent_root, lp->valuestring, sizeof(lg->parent_root) - 1);
                        lg->parent_root[sizeof(lg->parent_root) - 1] = '\0';
                    }
                    cJSON *lt = cJSON_GetObjectItem(link_json, "type");
                    lg->type = cJSON_IsString(lt) ? linked_goal_type_from_string(lt->valuestring) : LINK_TYPE_ANY;
                    li++;
                }
            }
        }

        (*goals_array)[i++] = new_goal;
    }
    *count = i;
}

/**
 * @brief Parses the "decorations" array from the template JSON file.
 *
 * Decorations are manual layout elements like text headers, lines, and arrows.
 * They are only rendered when manual layout mode is active.
 *
 * @param decorations_json The cJSON array for the "decorations" key from the template file.
 * @param lang_json The cJSON object from the language file.
 * @param decorations_array A pointer to the array of DecorationElement pointers to be populated.
 * @param count A pointer to an integer that will store the number of decorations parsed.
 */
static void tracker_parse_decorations(cJSON *decorations_json, cJSON *lang_json,
                                      DecorationElement ***decorations_array, int *count) {
    if (!decorations_json) {
        *count = 0;
        return;
    }

    *count = cJSON_GetArraySize(decorations_json);
    if (*count <= 0) {
        *count = 0;
        return;
    }

    *decorations_array = (DecorationElement **) calloc(*count, sizeof(DecorationElement *));
    int i = 0;
    cJSON *item_json = nullptr;
    cJSON_ArrayForEach(item_json, decorations_json) {
        auto *elem = (DecorationElement *) calloc(1, sizeof(DecorationElement));

        // Parse ID
        cJSON *id_json = cJSON_GetObjectItem(item_json, "id");
        if (cJSON_IsString(id_json)) {
            strncpy(elem->id, id_json->valuestring, sizeof(elem->id) - 1);
            elem->id[sizeof(elem->id) - 1] = '\0';
        }

        // Parse type
        cJSON *type_json = cJSON_GetObjectItem(item_json, "type");
        if (cJSON_IsString(type_json)) {
            if (strcmp(type_json->valuestring, "text_header") == 0) {
                elem->type = DECORATION_TEXT_HEADER;
            } else if (strcmp(type_json->valuestring, "line") == 0) {
                elem->type = DECORATION_LINE;
            } else if (strcmp(type_json->valuestring, "arrow") == 0) {
                elem->type = DECORATION_ARROW;
            }
        }

        // Parse display text from lang file, falling back to template
        if (elem->type == DECORATION_TEXT_HEADER) {
            // Try lang file first: "decoration.<id>"
            char lang_key[256];
            snprintf(lang_key, sizeof(lang_key), "decoration.%s", elem->id);
            cJSON *lang_val = lang_json ? cJSON_GetObjectItem(lang_json, lang_key) : nullptr;
            if (cJSON_IsString(lang_val)) {
                strncpy(elem->display_text, lang_val->valuestring, sizeof(elem->display_text) - 1);
            } else {
                cJSON *text_json = cJSON_GetObjectItem(item_json, "text");
                if (cJSON_IsString(text_json)) {
                    strncpy(elem->display_text, text_json->valuestring, sizeof(elem->display_text) - 1);
                } else {
                    // Fallback to ID so display text isn't empty
                    strncpy(elem->display_text, elem->id, sizeof(elem->display_text) - 1);
                }
            }
            elem->display_text[sizeof(elem->display_text) - 1] = '\0';

            // Parse linked goals for text headers
            cJSON *linked_json = cJSON_GetObjectItem(item_json, "linked_goals");
            int linked_count = cJSON_GetArraySize(linked_json);
            if (linked_count > 0) {
                elem->linked_goals = (CounterLinkedGoal *) calloc(linked_count, sizeof(CounterLinkedGoal));
                if (elem->linked_goals) {
                    elem->linked_goal_count = linked_count;
                    cJSON *lg_json = nullptr;
                    int li = 0;
                    cJSON_ArrayForEach(lg_json, linked_json) {
                        CounterLinkedGoal *lg = &elem->linked_goals[li];
                        cJSON *lr = cJSON_GetObjectItem(lg_json, "root_name");
                        cJSON *ls = cJSON_GetObjectItem(lg_json, "stage_id");
                        cJSON *lp = cJSON_GetObjectItem(lg_json, "parent_root");
                        if (cJSON_IsString(lr)) {
                            strncpy(lg->root_name, lr->valuestring, sizeof(lg->root_name) - 1);
                            lg->root_name[sizeof(lg->root_name) - 1] = '\0';
                        }
                        if (cJSON_IsString(ls)) {
                            strncpy(lg->stage_id, ls->valuestring, sizeof(lg->stage_id) - 1);
                            lg->stage_id[sizeof(lg->stage_id) - 1] = '\0';
                        }
                        if (cJSON_IsString(lp)) {
                            strncpy(lg->parent_root, lp->valuestring, sizeof(lg->parent_root) - 1);
                            lg->parent_root[sizeof(lg->parent_root) - 1] = '\0';
                        }
                        cJSON *lt = cJSON_GetObjectItem(lg_json, "type");
                        lg->type = cJSON_IsString(lt) ? linked_goal_type_from_string(lt->valuestring) : LINK_TYPE_ANY;
                        li++;
                    }
                }
            }
        }

        // Line fields
        if (elem->type == DECORATION_LINE) {
            cJSON *thickness_json = cJSON_GetObjectItem(item_json, "thickness");
            if (cJSON_IsNumber(thickness_json)) elem->thickness = (float) thickness_json->valuedouble;
            else elem->thickness = 2.0f;

            cJSON *opacity_json = cJSON_GetObjectItem(item_json, "opacity");
            if (cJSON_IsNumber(opacity_json)) elem->opacity = (float) opacity_json->valuedouble;
            else elem->opacity = 1.0f;

            parse_manual_pos(item_json, "pos2", &elem->pos2);
        }

        // Arrow fields
        if (elem->type == DECORATION_ARROW) {
            cJSON *thickness_json = cJSON_GetObjectItem(item_json, "thickness");
            if (cJSON_IsNumber(thickness_json)) elem->thickness = (float) thickness_json->valuedouble;
            else elem->thickness = 2.0f;

            cJSON *arrowhead_json = cJSON_GetObjectItem(item_json, "arrowhead_size");
            if (cJSON_IsNumber(arrowhead_json)) elem->arrowhead_size = (float) arrowhead_json->valuedouble;
            else elem->arrowhead_size = 12.0f;

            parse_manual_pos(item_json, "pos2", &elem->pos2);

            // Parse bends
            elem->bend_count = 0;
            cJSON *bends_json = cJSON_GetObjectItem(item_json, "bends");
            if (bends_json && cJSON_IsArray(bends_json)) {
                int bend_idx = 0;
                cJSON *bend_item = nullptr;
                cJSON_ArrayForEach(bend_item, bends_json) {
                    if (bend_idx >= MAX_ARROW_BENDS) break;
                    cJSON *bx = cJSON_GetObjectItem(bend_item, "x");
                    cJSON *by = cJSON_GetObjectItem(bend_item, "y");
                    if (cJSON_IsNumber(bx) && cJSON_IsNumber(by)) {
                        elem->bends[bend_idx].x =
                                fminf(fmaxf((float) bx->valuedouble, -MANUAL_POS_MAX), MANUAL_POS_MAX);
                        elem->bends[bend_idx].y =
                                fminf(fmaxf((float) by->valuedouble, -MANUAL_POS_MAX), MANUAL_POS_MAX);
                        elem->bends[bend_idx].is_set = true;
                        bend_idx++;
                    }
                }
                elem->bend_count = bend_idx;
            }

            // Goal linking
            cJSON *start_root_json = cJSON_GetObjectItem(item_json, "start_goal_root");
            if (cJSON_IsString(start_root_json)) {
                strncpy(elem->start_goal_root, start_root_json->valuestring, sizeof(elem->start_goal_root) - 1);
                elem->start_goal_root[sizeof(elem->start_goal_root) - 1] = '\0';
            }
            cJSON *start_stage_json = cJSON_GetObjectItem(item_json, "start_goal_stage");
            if (cJSON_IsString(start_stage_json)) {
                strncpy(elem->start_goal_stage, start_stage_json->valuestring, sizeof(elem->start_goal_stage) - 1);
                elem->start_goal_stage[sizeof(elem->start_goal_stage) - 1] = '\0';
            }
            cJSON *end_root_json = cJSON_GetObjectItem(item_json, "end_goal_root");
            if (cJSON_IsString(end_root_json)) {
                strncpy(elem->end_goal_root, end_root_json->valuestring, sizeof(elem->end_goal_root) - 1);
                elem->end_goal_root[sizeof(elem->end_goal_root) - 1] = '\0';
            }
            cJSON *end_stage_json = cJSON_GetObjectItem(item_json, "end_goal_stage");
            if (cJSON_IsString(end_stage_json)) {
                strncpy(elem->end_goal_stage, end_stage_json->valuestring, sizeof(elem->end_goal_stage) - 1);
                elem->end_goal_stage[sizeof(elem->end_goal_stage) - 1] = '\0';
            }

            cJSON *opacity_before_json = cJSON_GetObjectItem(item_json, "opacity_before");
            if (cJSON_IsNumber(opacity_before_json)) elem->opacity_before = (float) opacity_before_json->valuedouble;
            else elem->opacity_before = (float) ADVANCELY_FADED_ALPHA / 255.0f;

            cJSON *opacity_after_json = cJSON_GetObjectItem(item_json, "opacity_after");
            if (cJSON_IsNumber(opacity_after_json)) elem->opacity_after = (float) opacity_after_json->valuedouble;
            else elem->opacity_after = 1.0f;
        }

        // Parse position
        parse_manual_pos(item_json, "pos", &elem->pos);

        (*decorations_array)[i++] = elem;
    }
}

/**
 * @brief Updates unlock progress from a pre-loaded cJSON object and counts completed unlocks.
 * @param t A pointer to the Tracker struct.
 * @param player_unlocks_json The parsed player unlocks JSON file.
 */
static void tracker_update_unlock_progress(Tracker *t, const cJSON *player_unlocks_json) {
    if (!player_unlocks_json) return;

    // printf("[TRACKER] Reading player unlocks from: %s\n", t->unlocks_path);

    cJSON *obtained_obj = cJSON_GetObjectItem(player_unlocks_json, "obtained"); // Top level object in unlocks file
    if (!obtained_obj) {
        log_message(LOG_ERROR, "[TRACKER] Failed to find 'obtained' object in player unlocks file.\n");
        return;
    }

    t->template_data->unlocks_completed_count = 0;

    for (int i = 0; i < t->template_data->unlock_count; i++) {
        TrackableItem *unlock = t->template_data->unlocks[i];
        cJSON *unlock_status = cJSON_GetObjectItem(obtained_obj, unlock->root_name);

        // Check if the unlock is obtained
        if (cJSON_IsTrue(unlock_status)) {
            unlock->done = true;
            t->template_data->unlocks_completed_count++;
        } else {
            unlock->done = false;
        }
    }
}


/**
 * @brief Updates the 'done' status of custom goals by reading from the settings file.
 * @param t A pointer to the Tracker struct.
 * @param settings_json A pointer to the parsed settings.json cJSON object.
 */
// Apply a single custom_progress subtree to the tracker's in-memory custom goal items.
// When merge == true, booleans OR and counters SUM across multiple calls; caller must
// reset items to defaults before the first call. When false, each call overwrites state.
static void apply_custom_progress_subtree(Tracker *t, cJSON *progress_obj, bool merge) {
    if (!progress_obj) return;
    for (int i = 0; i < t->template_data->custom_goal_count; i++) {
        TrackableItem *item = t->template_data->custom_goals[i];
        cJSON *j = cJSON_GetObjectItem(progress_obj, item->root_name);
        if (!j) continue;

        if (item->goal == -1) {
            if (cJSON_IsObject(j)) {
                // New schema: separate completion + progress so toggling the checkbox
                // does not destroy the running counter.
                cJSON *completed = cJSON_GetObjectItem(j, "completed");
                cJSON *progress = cJSON_GetObjectItem(j, "progress");
                bool is_completed = cJSON_IsBool(completed) && cJSON_IsTrue(completed);
                if (is_completed) {
                    item->done = true;
                    item->is_manually_completed = true;
                }
                if (cJSON_IsNumber(progress)) {
                    if (merge) item->progress += progress->valueint;
                    else item->progress = progress->valueint;
                }
            } else if (cJSON_IsTrue(j)) {
                // Legacy bool-true: treated as completion only, no implied progress bump.
                item->done = true;
                item->is_manually_completed = true;
            } else if (cJSON_IsNumber(j)) {
                if (merge) item->progress += j->valueint;
                else item->progress = j->valueint;
            }
        } else if (item->goal > 0) {
            if (cJSON_IsNumber(j)) {
                if (merge) item->progress += j->valueint;
                else item->progress = j->valueint;
            }
            item->done = (item->progress >= item->goal);
        } else {
            if (cJSON_IsTrue(j)) {
                item->done = true;
                item->is_manually_completed = true;
                if (item->progress < 1) item->progress = 1;
            }
        }
    }
}

// Numeric counter contribution: subtree has progress > 0 (object-schema "progress"
// field OR a plain number value). The cJSON_IsTrue legacy bool is *not* a value
// contribution; it's a manual completion only.
static bool custom_subtree_value_contributes(cJSON *sub, const char *root_name) {
    if (!cJSON_IsObject(sub)) return false;
    cJSON *j = cJSON_GetObjectItem(sub, root_name);
    if (!j) return false;
    if (cJSON_IsObject(j)) {
        cJSON *progress = cJSON_GetObjectItem(j, "progress");
        return cJSON_IsNumber(progress) && progress->valueint > 0;
    }
    return cJSON_IsNumber(j) && j->valueint > 0;
}

// Manual completion: subtree has the checkbox ticked (object-schema "completed":true
// or legacy cJSON_IsTrue). Numeric progress alone is not a manual completion.
static bool custom_subtree_manual_completes(cJSON *sub, const char *root_name) {
    if (!cJSON_IsObject(sub)) return false;
    cJSON *j = cJSON_GetObjectItem(sub, root_name);
    if (!j) return false;
    if (cJSON_IsObject(j)) {
        cJSON *completed = cJSON_GetObjectItem(j, "completed");
        return cJSON_IsBool(completed) && cJSON_IsTrue(completed);
    }
    return cJSON_IsTrue(j);
}

typedef bool (*custom_subtree_pred)(cJSON *, const char *);

// Identifies the sole contributor UUID for a custom goal using the supplied
// predicate. uuid_filter non-null = HOST_ONLY mode (only that subtree counts);
// uuid_filter null = ANY_PLAYER mode (lone contributor, empty for 0 or 2+).
static void compute_custom_lone_contributor(cJSON *section_obj, const char *uuid_filter,
                                            const char *root_name, custom_subtree_pred pred,
                                            char *out, size_t out_size) {
    if (out_size == 0) return;
    out[0] = '\0';
    if (!section_obj || !cJSON_IsObject(section_obj) || !root_name || !pred) return;

    if (uuid_filter && uuid_filter[0] != '\0') {
        cJSON *sub = cJSON_GetObjectItem(section_obj, uuid_filter);
        if (sub && pred(sub, root_name)) {
            strncpy(out, uuid_filter, out_size - 1);
            out[out_size - 1] = '\0';
        }
        return;
    }

    int hits = 0;
    const char *match = nullptr;
    for (cJSON *child = section_obj->child; child; child = child->next) {
        if (!cJSON_IsObject(child)) continue;
        if (pred(child, root_name)) {
            hits++;
            if (hits == 1) match = child->string;
            if (hits > 1) return;
        }
    }
    if (hits == 1 && match) {
        strncpy(out, match, out_size - 1);
        out[out_size - 1] = '\0';
    }
}

// uuid == nullptr (or empty) means "merge across all UUIDs in custom_progress" (used
// for the host's All-Players view when coop_custom_goal_mode == ANY_PLAYER). Otherwise
// read from the specific UUID's subtree (falling back to legacy flat schema).
static void tracker_update_custom_progress(Tracker *t, cJSON *settings_json, const AppSettings *settings,
                                           const char *uuid) {
    (void) settings;

    // Always reset items to defaults first so empty/missing data renders as blank.
    for (int i = 0; i < t->template_data->custom_goal_count; i++) {
        TrackableItem *item = t->template_data->custom_goals[i];
        item->done = false;
        item->is_manually_completed = false;
        item->progress = 0;
        item->custom_contributor_uuid[0] = '\0';
        item->manual_completer_uuid[0] = '\0';
    }

    if (!settings_json) {
        log_message(LOG_INFO, "[TRACKER] Failed to load or parse settings file.\n");
        return;
    }

    cJSON *section_obj = cJSON_GetObjectItem(settings_json, "custom_progress");
    if (!cJSON_IsObject(section_obj)) return;

    if (uuid && uuid[0] != '\0') {
        cJSON *sub = cJSON_GetObjectItem(section_obj, uuid);
        if (cJSON_IsObject(sub)) {
            apply_custom_progress_subtree(t, sub, false);
        } else {
            // Legacy flat fallback: if section has any primitive children, treat as flat.
            for (cJSON *c = section_obj->child; c; c = c->next) {
                if (!cJSON_IsObject(c)) {
                    apply_custom_progress_subtree(t, section_obj, false);
                    break;
                }
            }
        }
    } else {
        bool merged_any_subtree = false;
        for (cJSON *child = section_obj->child; child; child = child->next) {
            if (cJSON_IsObject(child)) {
                apply_custom_progress_subtree(t, child, true);
                merged_any_subtree = true;
            }
        }
        if (!merged_any_subtree) {
            apply_custom_progress_subtree(t, section_obj, false);
        }
    }

    // Coop: stamp per-goal contributor UUIDs. Two independent dimensions:
    //   - custom_contributor_uuid: lone counter-value contributor (progress > 0).
    //   - manual_completer_uuid: lone manual-checkbox completer (done flag).
    // HOST_ONLY mode passes the host's UUID as a filter; ANY_PLAYER mode passes
    // nullptr (lone-contributor logic returns empty if 0 or 2+ players).
    for (int i = 0; i < t->template_data->custom_goal_count; i++) {
        TrackableItem *item = t->template_data->custom_goals[i];
        // Value face only applies to counter goals (goal != 0).
        if (item->goal != 0) {
            compute_custom_lone_contributor(section_obj, uuid, item->root_name,
                                            custom_subtree_value_contributes,
                                            item->custom_contributor_uuid,
                                            sizeof(item->custom_contributor_uuid));
        }
        // Manual checkbox face applies to anything with a manual override
        // (goal <= 0 or goal == -1 — same condition as the rendered checkbox).
        if (item->goal <= 0 || item->goal == -1) {
            compute_custom_lone_contributor(section_obj, uuid, item->root_name,
                                            custom_subtree_manual_completes,
                                            item->manual_completer_uuid,
                                            sizeof(item->manual_completer_uuid));
        }
    }
}

/**
 * @brief Checks if a goal is completed by root_name, optional stage_id, and optional parent_root.
 * Used by arrow goal linking, counter goals and automatic stat completion (soon).
 *
 * When @p type is LINK_TYPE_ANY the legacy search order is used (advancements, then stats,
 * then unlocks/custom/multi-stage/counters) and the first matching root_name wins. Any other
 * value restricts the search to that single section, so identically-named goals in different
 * sections cannot collide (e.g. a "pufferfish" stat vs. a "pufferfish" advancement criterion).
 */
static bool is_goal_completed_by_root(const TemplateData *td, const char *root_name,
                                      const char *stage_id, const char *parent_root,
                                      LinkedGoalType type = LINK_TYPE_ANY) {
    if (!td || !root_name || root_name[0] == '\0') return false;

    // Check advancements
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_ADVANCEMENT)
        for (int j = 0; j < td->advancement_count; j++) {
            if (!td->advancements[j]) continue;
            if (strcmp(td->advancements[j]->root_name, root_name) == 0 &&
                (!parent_root || parent_root[0] == '\0'))
                return td->advancements[j]->done;
            // Check criteria
            for (int k = 0; k < td->advancements[j]->criteria_count; k++) {
                if (td->advancements[j]->criteria[k] &&
                    strcmp(td->advancements[j]->criteria[k]->root_name, root_name) == 0) {
                    // If parent_root is specified, match the parent advancement
                    if (parent_root && parent_root[0] != '\0') {
                        if (strcmp(td->advancements[j]->root_name, parent_root) != 0) continue;
                    }
                    return td->advancements[j]->criteria[k]->done;
                }
            }
        }
    // Check stats
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_STAT)
        for (int j = 0; j < td->stat_count; j++) {
            if (!td->stats[j]) continue;
            if (strcmp(td->stats[j]->root_name, root_name) == 0 &&
                (!parent_root || parent_root[0] == '\0'))
                return td->stats[j]->done;
            for (int k = 0; k < td->stats[j]->criteria_count; k++) {
                if (td->stats[j]->criteria[k] &&
                    strcmp(td->stats[j]->criteria[k]->root_name, root_name) == 0) {
                    if (parent_root && parent_root[0] != '\0') {
                        if (strcmp(td->stats[j]->root_name, parent_root) != 0) continue;
                    }
                    return td->stats[j]->criteria[k]->done;
                }
            }
        }
    // Check unlocks
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_UNLOCK)
        for (int j = 0; j < td->unlock_count; j++) {
            if (td->unlocks[j] && strcmp(td->unlocks[j]->root_name, root_name) == 0)
                return td->unlocks[j]->done;
        }
    // Check custom goals
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_CUSTOM)
        for (int j = 0; j < td->custom_goal_count; j++) {
            if (td->custom_goals[j] && strcmp(td->custom_goals[j]->root_name, root_name) == 0)
                return td->custom_goals[j]->done;
        }
    // Check multi-stage goals
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_MULTI_STAGE)
        for (int j = 0; j < td->multi_stage_goal_count; j++) {
            MultiStageGoal *msg = td->multi_stage_goals[j];
            if (!msg || strcmp(msg->root_name, root_name) != 0) continue;
            if (!stage_id || stage_id[0] == '\0') {
                return msg->current_stage >= msg->stage_count - 1;
            }
            for (int k = 0; k < msg->stage_count; k++) {
                if (msg->stages[k] && strcmp(msg->stages[k]->stage_id, stage_id) == 0) {
                    return msg->current_stage > k;
                }
            }
        }
    // Check counter goals
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_COUNTER)
        for (int j = 0; j < td->counter_goal_count; j++) {
            if (td->counter_goals[j] && strcmp(td->counter_goals[j]->root_name, root_name) == 0)
                return td->counter_goals[j]->done;
        }
    return false;
}

/**
 * @brief Checks if linked goals are satisfied based on mode (AND/OR).
 * Returns true if auto-completion should trigger.
 */
static bool check_linked_goals_satisfied(const TemplateData *td, const CounterLinkedGoal *linked_goals,
                                         int linked_goal_count, LinkedGoalMode mode) {
    if (linked_goal_count <= 0 || !linked_goals) return false;

    if (mode == LINKED_GOAL_AND) {
        // All linked goals must be completed
        for (int j = 0; j < linked_goal_count; j++) {
            if (!is_goal_completed_by_root(td, linked_goals[j].root_name,
                                           linked_goals[j].stage_id, linked_goals[j].parent_root,
                                           linked_goals[j].type)) {
                return false; // any goal not completed
            }
        }
        return true; // all completed
    } else {
        // At least one linked goal must be completed (OR mode)
        for (int j = 0; j < linked_goal_count; j++) {
            if (is_goal_completed_by_root(td, linked_goals[j].root_name,
                                          linked_goals[j].stage_id, linked_goals[j].parent_root,
                                          linked_goals[j].type)) {
                return true; // any goal completed
            }
        }
        return false; // none completed
    }
}

/**
 * @brief Resolves the numbers a goal shows next to its name, for a mirror stage to borrow.
 *
 * Each section reports what it already shows on the tracker: a stat's value against its target, an
 * advancement's completed criteria, a custom goal's count, a multi-stage goal's stage, a counter's
 * completed links. Goals that show no number at all (advancement criteria, unlocks, plain toggles)
 * report a target of 0, and an open-ended custom goal reports -1.
 */
static void resolve_goal_numbers_by_root(const TemplateData *td, const CounterLinkedGoal *lg,
                                         int *out_progress, int *out_target) {
    *out_progress = 0;
    *out_target = 0;
    if (!td || !lg || lg->root_name[0] == '\0') return;

    const char *root_name = lg->root_name;
    const char *parent_root = lg->parent_root;
    const char *stage_id = lg->stage_id;
    const LinkedGoalType type = lg->type;
    const bool has_parent = (parent_root[0] != '\0');

    if (type == LINK_TYPE_ANY || type == LINK_TYPE_ADVANCEMENT) {
        for (int j = 0; j < td->advancement_count; j++) {
            TrackableCategory *adv = td->advancements[j];
            if (!adv) continue;
            if (!has_parent && strcmp(adv->root_name, root_name) == 0) {
                // A recipe or a single-criterion advancement has nothing to count.
                if (adv->criteria_progress_total > 1) {
                    *out_progress = adv->completed_criteria_count;
                    *out_target = adv->criteria_progress_total;
                }
                return;
            }
            // A single criterion is done or not; it carries no value of its own.
            for (int k = 0; k < adv->criteria_count; k++) {
                if (adv->criteria[k] && strcmp(adv->criteria[k]->root_name, root_name) == 0 &&
                    (!has_parent || strcmp(adv->root_name, parent_root) == 0))
                    return;
            }
        }
    }
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_STAT) {
        for (int j = 0; j < td->stat_count; j++) {
            TrackableCategory *stat = td->stats[j];
            if (!stat) continue;
            if (!has_parent && strcmp(stat->root_name, root_name) == 0) {
                // A lone sub-stat is the category's own value (that is how the tracker draws it);
                // a category holding several counts how many of them are done.
                if (stat->criteria_count == 1 && stat->criteria[0]) {
                    // A hidden "(0/1)" stays hidden on a stage mirroring it too.
                    if (item_progress_hidden(stat->criteria[0])) return;
                    *out_progress = stat->criteria[0]->progress;
                    *out_target = (stat->criteria[0]->goal > 0) ? stat->criteria[0]->goal : -1;
                } else if (stat->criteria_count > 1) {
                    *out_progress = stat->completed_criteria_count;
                    *out_target = stat->criteria_count;
                }
                return;
            }
            for (int k = 0; k < stat->criteria_count; k++) {
                TrackableItem *sub = stat->criteria[k];
                if (!sub || strcmp(sub->root_name, root_name) != 0) continue;
                if (has_parent && strcmp(stat->root_name, parent_root) != 0) continue;
                if (item_progress_hidden(sub)) return;
                *out_progress = sub->progress;
                *out_target = (sub->goal > 0) ? sub->goal : -1;
                return;
            }
        }
    }
    // An unlock is done or not.
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_UNLOCK) {
        for (int j = 0; j < td->unlock_count; j++) {
            if (td->unlocks[j] && strcmp(td->unlocks[j]->root_name, root_name) == 0) return;
        }
    }
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_CUSTOM) {
        for (int j = 0; j < td->custom_goal_count; j++) {
            TrackableItem *cg = td->custom_goals[j];
            if (!cg || strcmp(cg->root_name, root_name) != 0) continue;
            // A plain on/off goal has no count; a targeted or open-ended one does.
            if (cg->goal > 0 && !item_progress_hidden(cg)) {
                *out_progress = cg->progress;
                *out_target = cg->goal;
            } else if (cg->goal == -1) {
                *out_progress = cg->progress;
                *out_target = -1;
            }
            return;
        }
    }
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_MULTI_STAGE) {
        for (int j = 0; j < td->multi_stage_goal_count; j++) {
            MultiStageGoal *msg = td->multi_stage_goals[j];
            if (!msg || strcmp(msg->root_name, root_name) != 0) continue;
            if (stage_id[0] == '\0') {
                // The whole goal counts the stages it has cleared; the final stage is the finish line.
                if (msg->stage_count > 1) {
                    *out_progress = ms_cleared_stage_count(msg);
                    *out_target = msg->stage_count - 1;
                }
                return;
            }
            for (int k = 0; k < msg->stage_count; k++) {
                SubGoal *stage = msg->stages ? msg->stages[k] : nullptr;
                if (!stage || strcmp(stage->stage_id, stage_id) != 0) continue;
                // Whatever that stage shows, including a stage that is itself a mirror (its numbers
                // are already resolved, so this never recurses).
                *out_progress = ms_stage_shown_progress(stage);
                *out_target = ms_stage_shown_target(stage);
                return;
            }
            return;
        }
    }
    if (type == LINK_TYPE_ANY || type == LINK_TYPE_COUNTER) {
        for (int j = 0; j < td->counter_goal_count; j++) {
            CounterGoal *counter = td->counter_goals[j];
            if (!counter || strcmp(counter->root_name, root_name) != 0) continue;
            // A counter is its count of completed links out of all of them, as it reads everywhere else.
            if (counter->linked_goal_count > 0) {
                *out_progress = counter->completed_count;
                *out_target = counter->linked_goal_count;
            }
            return;
        }
    }
}

/**
 * @brief Re-resolves what every mirror stage shows from the goal it mirrors.
 *
 * Called from tracker_calculate_overall_progress, which every update path ends with, so the numbers
 * are fresh before the tracker draws them and before they go over IPC to the overlay. Completion is
 * not touched here: a mirror stage carries its target as its only linked goal, which the linked-goal
 * passes have already resolved, under the same 32-deep chain limit as every other linked goal.
 */
static void tracker_update_mirror_stages(TemplateData *td) {
    if (!td) return;
    // A mirror can point at another mirror, and template order says nothing about which of the two
    // resolves first, so repeat until the numbers stop moving. Same 32-deep guard the linked-goal
    // passes use, and for the same reason: it bounds a circular reference.
    for (int guard = 0; guard < 32; guard++) {
        bool changed = false;
        for (int i = 0; i < td->multi_stage_goal_count; i++) {
            MultiStageGoal *goal = td->multi_stage_goals[i];
            if (!goal) continue;
            for (int j = 0; j < goal->stage_count; j++) {
                SubGoal *stage = goal->stages ? goal->stages[j] : nullptr;
                if (!stage || stage->type != SUBGOAL_MIRROR) continue;
                int progress = 0;
                int required = 0;
                resolve_goal_numbers_by_root(td, &stage->mirror_target, &progress, &required);
                if (progress != stage->mirror_progress || required != stage->mirror_required) {
                    stage->mirror_progress = progress;
                    stage->mirror_required = required;
                    changed = true;
                }
            }
        }
        if (!changed) break;
    }
}

// Computes a multi-stage goal's current_stage as the leading run of satisfied stages.
// base_satisfied[j] holds each stage's own satisfaction (game trigger OR linked goals); the
// final MANUAL stage must be left false. Stages flagged complete_with_next are additionally
// satisfied when the next stage is satisfied, propagated backward so a completed later stage
// pulls earlier opted-in stages forward. The three progression paths share this so the
// leading-run logic lives in one place.
static int ms_compute_current_stage(MultiStageGoal *goal, std::vector<bool> &base_satisfied) {
    int n = goal->stage_count;
    if (n <= 0) return 0;
    // Backward propagation of the "complete with next stage" rule. A stage inside an any-order group
    // looks past its own group, so a count stage grouped with another step stays open until the stage
    // after the group is reached, whichever member of its own group finishes first.
    for (int j = n - 2; j >= 0; j--) {
        if (!goal->stages[j] || !goal->stages[j]->complete_with_next) continue;
        int next = j + 1;
        if (ms_stage_links_next(goal, j)) {
            ms_stage_group_range(goal, j, nullptr, &next);
            next++;
        }
        if (next >= n) continue;
        int group_first = next, group_last = next;
        ms_stage_group_range(goal, next, &group_first, &group_last);
        bool next_done = false;
        for (int k = group_first; k <= group_last && !next_done; k++) next_done = base_satisfied[k];
        if (next_done) base_satisfied[j] = true;
    }
    for (int j = 0; j < n; j++) {
        if (goal->stages[j]) goal->stages[j]->satisfied = base_satisfied[j];
    }
    // Leading run of satisfied stages (the final MANUAL stage never counts).
    int stage = 0;
    for (int j = 0; j < n; j++) {
        if (!goal->stages[j] || goal->stages[j]->type == SUBGOAL_MANUAL) break;
        if (base_satisfied[j]) stage = j + 1;
        else break;
    }
    return stage;
}

/**
 * @brief Updates multi-stage goal progress from preloaded cJSON objects.
 * @param t A pointer to the Tracker struct.
 * @param player_adv_json The parsed player advancements JSON file.
 * @param player_stats_json The parsed player stats JSON file.
 * @param player_unlocks_json The parsed player unlocks JSON file.
 * @param version The game version from the MC_Version enum.
 * @param hermes_stat_floor When true, a stat stage keeps the higher of its stored progress and the
 *        value just read from disk (see the floor in tracker_update).
 */
static bool tracker_update_multi_stage_progress(Tracker *t, const cJSON *player_adv_json,
                                                const cJSON *player_stats_json, const cJSON *player_unlocks_json,
                                                MC_Version version, const AppSettings *settings,
                                                bool hermes_stat_floor) {
    if (t->template_data->multi_stage_goal_count == 0) return false;

    // Single-player tracking is one player's view, so every zero point read or written here is keyed
    // under them. Co-op goes through coop_apply_stat_stage_baselines instead, which sums the lobby.
    const char *self_uuid = settings ? settings->local_player.uuid : "";

    if (!player_adv_json && !player_stats_json) {
        log_message(LOG_INFO,
                    "[TRACKER] Failed to load or parse player advancements or player stats file to update multi-stage goal progress.\n");

        return false;
    }

    bool any_changed = false;

    // Iterate through the multi-stage goals
    for (int i = 0; i < t->template_data->multi_stage_goal_count; i++) {
        MultiStageGoal *goal = t->template_data->multi_stage_goals[i];

        // Reset and re-evaluate progress from the start (important for world-changes when tracker is running)
        int previous_stage = goal->current_stage;
        goal->current_stage = 0;
        std::vector<bool> base_satisfied(goal->stage_count, false);

        // Loop through each stage sequentially to determine the current progress
        for (int j = 0; j < goal->stage_count; j++) {
            SubGoal *stage_to_check = goal->stages[j];
            bool stage_completed = false; // Default to false
            int current_progress = 0;
            bool stat_found = false;

            // Stop checking if we are on the final stage (SUBGOAL_MANUAL), anything that isn't "stat" or "advancement"
            if (stage_to_check->type == SUBGOAL_MANUAL) break;

            // Which player file backs this stage's trigger. A file that failed to parse (a read that
            // landed mid-write) arrives here as nullptr, and clearing the stage from it would collapse
            // the goal to an earlier stage until the next successful read - which the compact overlay
            // then re-pops as a fresh completion. Every other disk-update path bails out on an
            // unreadable file, so do the same per stage and keep the last known state.
            bool source_missing = false;
            switch (stage_to_check->type) {
                case SUBGOAL_ADVANCEMENT:
                    source_missing = !player_adv_json;
                    break;
                case SUBGOAL_CRITERION:
                    source_missing = (version >= MC_VERSION_1_12) ? !player_adv_json : !player_stats_json;
                    break;
                case SUBGOAL_UNLOCK:
                    source_missing = !player_unlocks_json;
                    break;
                case SUBGOAL_STAT:
                    source_missing = !player_stats_json;
                    break;
                default:
                    break;
            }
            if (source_missing) {
                // Stat stages re-derive live from current_stat_progress (Hermes keeps it accurate),
                // every other type falls back to the flag the last successful read stored.
                bool game_met = (stage_to_check->type == SUBGOAL_STAT)
                                    ? (stage_to_check->required_progress > 0 &&
                                       ms_stat_stage_counts(stage_to_check) &&
                                       stage_to_check->current_stat_progress >= stage_to_check->required_progress)
                                    : stage_to_check->game_trigger_met;
                base_satisfied[j] = game_met ||
                                    (stage_to_check->linked_goal_count > 0 &&
                                     check_linked_goals_satisfied(t->template_data, stage_to_check->linked_goals,
                                                                  stage_to_check->linked_goal_count,
                                                                  stage_to_check->linked_goal_mode));
                continue;
            }

            // Only raw compares meaningfully against raw: a stage counting from when it was reached
            // holds a count, and the value this player was last seen at lives in the store.
            int stored_stat_raw = 0;
            const bool had_stat_raw = ms_stat_raw_for_player(t, self_uuid, goal, stage_to_check,
                                                             &stored_stat_raw);
            stage_to_check->current_stat_progress = 0;

            switch (stage_to_check->type) {
                case SUBGOAL_ADVANCEMENT:
                    // We take the item with the root name then check if it is done then call this stage completed
                    if (player_adv_json) {
                        cJSON *adv_entry = cJSON_GetObjectItem(player_adv_json, stage_to_check->root_name);
                        // Get the entry for this advancement
                        if (adv_entry && cJSON_IsTrue(cJSON_GetObjectItem(adv_entry, "done"))) {
                            stage_completed = true;
                        }
                    }
                    break;

                case SUBGOAL_STAT: {
                    // Braces to create a new scope
                    if (version <= MC_VERSION_1_6_4) {
                        // For Legacy, we MUST look up the pre-calculated, snapshot-aware progress
                        // First check stats list
                        for (int c_idx = 0; c_idx < t->template_data->stat_count && !stat_found; c_idx++) {
                            for (int s_idx = 0; s_idx < t->template_data->stats[c_idx]->criteria_count; s_idx++) {
                                TrackableItem *sub = t->template_data->stats[c_idx]->criteria[s_idx];
                                if (strcmp(sub->root_name, stage_to_check->root_name) == 0) {
                                    current_progress = sub->progress;
                                    stat_found = true;
                                    break;
                                }
                            }
                        }
                        // If not found, check achievements list
                        if (!stat_found) {
                            for (int a_idx = 0; a_idx < t->template_data->advancement_count; a_idx++) {
                                TrackableCategory *ach = t->template_data->advancements[a_idx];
                                if (strcmp(ach->root_name, stage_to_check->root_name) == 0) {
                                    // For achievements, progress is based on the raw value from the file
                                    cJSON *stats_change = cJSON_GetObjectItem(player_stats_json, "stats-change");
                                    cJSON *stat_entry;
                                    cJSON_ArrayForEach(stat_entry, stats_change) {
                                        cJSON *item = stat_entry->child;
                                        if (item && strcmp(item->string, ach->root_name) == 0) {
                                            current_progress = item->valueint;
                                            stat_found = true;
                                            break;
                                        }
                                    }
                                    break;
                                }
                            }
                        }
                    } else if (version <= MC_VERSION_1_12_2) {
                        // MID ERA (and 1.12.x): Parse directly from the flat JSON structure
                        cJSON *stat_entry = cJSON_GetObjectItem(player_stats_json, stage_to_check->root_name);
                        if (cJSON_IsNumber(stat_entry)) {
                            current_progress = stat_entry->valueint;
                            stat_found = true;
                        }
                    } else {
                        // MODERN ERA: Parse directly from the nested "stats" object
                        cJSON *stats_obj = cJSON_GetObjectItem(player_stats_json, "stats");
                        if (stats_obj) {
                            char root_name_copy[192];
                            strncpy(root_name_copy, stage_to_check->root_name, sizeof(root_name_copy) - 1);
                            root_name_copy[sizeof(root_name_copy) - 1] = '\0';
                            char *item_key = strchr(root_name_copy, '/');
                            if (item_key) {
                                *item_key = '\0';
                                item_key++;
                                cJSON *category_obj = cJSON_GetObjectItem(stats_obj, root_name_copy);
                                if (category_obj) {
                                    cJSON *stat_value = cJSON_GetObjectItem(category_obj, item_key);
                                    if (cJSON_IsNumber(stat_value)) {
                                        current_progress = stat_value->valueint;
                                        stat_found = true;
                                    }
                                }
                            }
                        }
                    }

                    // A stats file that hasn't been rewritten yet reports the previous save's number,
                    // which would drop the stage back and re-pop it in the compact stack once Hermes
                    // raises it again. Stats only count up inside a world, so keep the stored value.
                    if (hermes_stat_floor && had_stat_raw && current_progress < stored_stat_raw) {
                        current_progress = stored_stat_raw;
                        stat_found = true;
                    }

                    // Records the value for this player and hands back what the stage shows them,
                    // which for a stage counting from when it was reached is the gain since then.
                    bool counting = true;
                    current_progress = ms_stat_progress_for_player(t, self_uuid, goal, stage_to_check,
                                                                   current_progress, &counting);
                    stage_to_check->stat_counting = counting;

                    // Check for completion. A required_progress of -1 is an infinite counter
                    // that never completes on its own (only via linked goals or complete_with_next).
                    if (stat_found && stage_to_check->required_progress > 0 && counting &&
                        current_progress >= stage_to_check->required_progress) {
                        stage_completed = true;
                    }
                    stage_to_check->current_stat_progress = current_progress;
                    break;
                }

                // Can use advancement criteria for a stage
                case SUBGOAL_CRITERION: {
                    // Advancement Criteria are not possible for Legacy (<= 1.6.4)
                    if (version >= MC_VERSION_1_12) {
                        // Modern Era: Check for the criterion key in player_adv_json
                        if (player_adv_json) {
                            cJSON *adv_entry = cJSON_GetObjectItem(player_adv_json, stage_to_check->parent_advancement);
                            if (adv_entry) {
                                cJSON *criteria_obj = cJSON_GetObjectItem(adv_entry, "criteria");
                                if (criteria_obj && cJSON_HasObjectItem(criteria_obj, stage_to_check->root_name)) {
                                    stage_completed = true;
                                }
                            }
                        }
                    } else if (version >= MC_VERSION_1_7_2) {
                        // Mid Era: Check for the biome name in the 'progress' array of player_stats_json (player stats file)
                        if (player_stats_json) {
                            cJSON *ach_entry = cJSON_GetObjectItem(player_stats_json,
                                                                   stage_to_check->parent_advancement);
                            if (ach_entry) {
                                cJSON *progress_array = cJSON_GetObjectItem(ach_entry, "progress");
                                if (cJSON_IsArray(progress_array)) {
                                    cJSON *progress_item;
                                    cJSON_ArrayForEach(progress_item, progress_array) {
                                        if (cJSON_IsString(progress_item) && strcmp(
                                                progress_item->valuestring, stage_to_check->root_name) == 0) {
                                            stage_completed = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    break;
                }

                // Check if certain unlock is done within a stage (25w14craftmine)
                case SUBGOAL_UNLOCK:
                    if (player_unlocks_json) {
                        cJSON *obtained_obj = cJSON_GetObjectItem(player_unlocks_json, "obtained");
                        if (obtained_obj) {
                            cJSON *unlock_status = cJSON_GetObjectItem(obtained_obj, stage_to_check->root_name);
                            if (cJSON_IsTrue(unlock_status)) {
                                stage_completed = true;
                            }
                        }
                    }
                    break;
                case SUBGOAL_MANUAL: // Already handled above, when string in subgoal ISN'T "stat" or "advancement"
                default:
                    break; // Manual stages are not updated here
            }

            // Store the game-trigger result so recalculation paths (which lack player files) can re-derive
            // current_stage and regress as well as advance.
            stage_to_check->game_trigger_met = stage_completed;

            // Base satisfaction for this stage: own game trigger OR linked goals. The
            // "complete with next stage" rule is applied afterwards by ms_compute_current_stage.
            // Chains of linked goals resolve through the fixed-point iteration in the caller.
            base_satisfied[j] = stage_completed ||
                                (stage_to_check->linked_goal_count > 0 &&
                                 check_linked_goals_satisfied(t->template_data, stage_to_check->linked_goals,
                                                              stage_to_check->linked_goal_count,
                                                              stage_to_check->linked_goal_mode));
        }

        goal->current_stage = ms_compute_current_stage(goal, base_satisfied);
        if (goal->current_stage != previous_stage) any_changed = true;

        // The stage the goal just landed on is the one that owns a baseline. Capturing here rather
        // than inside the walk above is deliberate: which stage is active is only known once
        // ms_compute_current_stage has run. Stage 0 on a fresh world, a stage entered right now and
        // a tracker started mid-stage all arrive here the same way - no baseline yet, so the value
        // read this pass becomes the zero point.
        if (ms_capture_stat_baseline(t, self_uuid, goal)) {
            t->stat_stage_baselines_dirty = true;
            any_changed = true;
        }
        // A goal that regressed (an undone linked goal, a world swap) drops the baselines of every
        // stage past the one it now stands on, so re-entering one snapshots afresh.
        if (ms_clear_stat_baselines_from(t, goal, ms_reached_last(goal, goal->current_stage) + 1)) {
            t->stat_stage_baselines_dirty = true;
        }
    }

    return any_changed;
}

/**
 * @brief Updates completion of manual custom goals (goal <= 0) via linked goals.
 * Returns true if any goal was newly completed this call (used for fixed-point iteration).
 */
static bool tracker_update_custom_goal_linked_goals(Tracker *t) {
    if (!t || !t->template_data) return false;
    TemplateData *td = t->template_data;
    bool any_changed = false;

    for (int i = 0; i < td->custom_goal_count; i++) {
        TrackableItem *cg = td->custom_goals[i];
        if (!cg || cg->goal > 0) continue; // Only manual goals (toggle / infinite counter)
        if (cg->linked_goal_count > 0 && !cg->done) {
            if (check_linked_goals_satisfied(td, cg->linked_goals,
                                             cg->linked_goal_count, cg->linked_goal_mode)) {
                cg->done = true;
                any_changed = true;
            }
        }
    }
    return any_changed;
}

/**
 * @brief Updates completion state of all counter goals by checking their linked goals.
 * Returns true if any counter changed state (used for fixed-point iteration).
 * Must be called before tracker_calculate_overall_progress.
 */
static bool tracker_update_counter_goals(Tracker *t) {
    if (!t || !t->template_data) return false;
    TemplateData *td = t->template_data;
    bool any_changed = false;
    for (int i = 0; i < td->counter_goal_count; i++) {
        CounterGoal *counter = td->counter_goals[i];
        if (!counter) continue;
        int completed = 0;
        for (int j = 0; j < counter->linked_goal_count; j++) {
            CounterLinkedGoal *lg = &counter->linked_goals[j];
            if (is_goal_completed_by_root(td, lg->root_name, lg->stage_id, lg->parent_root, lg->type)) {
                completed++;
            }
        }
        bool new_done = (counter->linked_goal_count > 0 && completed >= counter->linked_goal_count);
        if (counter->completed_count != completed || counter->done != new_done) any_changed = true;
        counter->completed_count = completed;
        counter->done = new_done;
    }
    return any_changed;
}

/**
 * @brief Updates stat completion based on linked goals (auto-completion).
 * Returns true if any stat or sub-stat was newly completed this call (used for fixed-point iteration).
 */
static bool tracker_update_stat_linked_goals(Tracker *t) {
    if (!t || !t->template_data) return false;
    TemplateData *td = t->template_data;
    bool any_changed = false;

    // Reset stat completion counts to recalculate with linked goals
    td->stats_completed_count = 0;
    td->stats_completed_criteria_count = 0;

    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *stat_cat = td->stats[i];
        if (!stat_cat) continue;

        // Check sub-stat linked goals
        stat_cat->completed_criteria_count = 0;
        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];
            if (!sub_stat) continue;

            // If sub-stat has linked goals and they are satisfied, auto-complete it
            if (sub_stat->linked_goal_count > 0 && !sub_stat->done) {
                if (check_linked_goals_satisfied(td, sub_stat->linked_goals,
                                                 sub_stat->linked_goal_count, sub_stat->linked_goal_mode)) {
                    sub_stat->done = true;
                    any_changed = true;
                }
            }
            if (sub_stat->done) stat_cat->completed_criteria_count++;
        }

        // Check stat category linked goals
        if (stat_cat->linked_goal_count > 0 && !stat_cat->done) {
            if (check_linked_goals_satisfied(td, stat_cat->linked_goals,
                                             stat_cat->linked_goal_count, stat_cat->linked_goal_mode)) {
                stat_cat->done = true;
                any_changed = true;
                // When the category is auto-completed, mark all children done too
                for (int j = 0; j < stat_cat->criteria_count; j++) {
                    if (stat_cat->criteria[j] && !stat_cat->criteria[j]->done) {
                        stat_cat->criteria[j]->done = true;
                    }
                }
                stat_cat->completed_criteria_count = stat_cat->criteria_count;
            }
        }

        // Recalculate parent done if all children are now done (might have changed from sub-stat linked goals)
        bool all_children_done = (stat_cat->criteria_count > 0 &&
                                  stat_cat->completed_criteria_count >= stat_cat->criteria_count);
        if (all_children_done && !stat_cat->done) {
            stat_cat->done = true;
            any_changed = true;
        }

        if (stat_cat->done) td->stats_completed_count++;
        td->stats_completed_criteria_count += stat_cat->completed_criteria_count;
    }
    return any_changed;
}

/**
 * @brief Re-derives every multi-stage goal's current_stage without player files in scope.
 * Used by recalculation paths (e.g. manual custom-goal toggles). Each stage is considered complete when its
 * game trigger is met (stat stages: live from current_stat_progress; other stages: the stored game_trigger_met
 * flag last set by a full update or Hermes event) OR its linked goals are satisfied. Because it fully recomputes
 * the leading run, it both advances and regresses (so unchecking a linked goal can re-open a stage).
 * The final stage is never auto-completed. Returns true if any goal changed (used for fixed-point iteration).
 */
static int ms_stage_from_known_state(TemplateData *td, MultiStageGoal *goal) {
    std::vector<bool> base_satisfied(goal->stage_count, false);
    for (int j = 0; j < goal->stage_count; j++) {
        SubGoal *stage = goal->stages[j];
        if (!stage || stage->type == SUBGOAL_MANUAL) break;
        // Stat stages re-derive live (Hermes/full updates keep current_stat_progress accurate); other
        // stage types rely on the stored game_trigger_met flag.
        bool game_met = (stage->type == SUBGOAL_STAT)
                            ? (stage->required_progress > 0 &&
                               ms_stat_stage_counts(stage) &&
                               stage->current_stat_progress >= stage->required_progress)
                            : stage->game_trigger_met;
        base_satisfied[j] = game_met ||
                            (stage->linked_goal_count > 0 &&
                             check_linked_goals_satisfied(td, stage->linked_goals,
                                                          stage->linked_goal_count, stage->linked_goal_mode));
    }
    return ms_compute_current_stage(goal, base_satisfied);
}

static bool tracker_update_multi_stage_linked_goals(Tracker *t) {
    if (!t || !t->template_data) return false;
    TemplateData *td = t->template_data;
    bool any_changed = false;

    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        MultiStageGoal *goal = td->multi_stage_goals[i];
        if (!goal) continue;
        int previous_stage = goal->current_stage;
        goal->current_stage = ms_stage_from_known_state(td, goal);
        if (goal->current_stage != previous_stage) any_changed = true;
    }
    return any_changed;
}

// True when an individually required goal of this kind and root name is part of the rule.
static bool rc_goal_listed(const RunCompletionRule *rule, RunCompletionGoalKind kind, const char *root_name) {
    for (int i = 0; i < rule->goal_ref_count; i++) {
        const RunCompletionGoalRef *ref = &rule->goal_refs[i];
        if (ref->kind == kind && strcmp(ref->root_name, root_name) == 0) return true;
    }
    return false;
}

// Reads the lang file's "run_completion.label" into completion_label (empty when it has none, in
// which case the counter derives a name from the types in the required set).
static void tracker_read_completion_label(TemplateData *td, const cJSON *lang_json) {
    td->completion_label[0] = '\0';
    const cJSON *label = lang_json ? cJSON_GetObjectItem(lang_json, "run_completion.label") : nullptr;
    if (label && cJSON_IsString(label) && label->valuestring) {
        strncpy(td->completion_label, label->valuestring, sizeof(td->completion_label) - 1);
        td->completion_label[sizeof(td->completion_label) - 1] = '\0';
    }
    td->completion_progress_label[0] = '\0';
    const cJSON *progress_label =
            lang_json ? cJSON_GetObjectItem(lang_json, "run_completion.progress_label") : nullptr;
    if (progress_label && cJSON_IsString(progress_label) && progress_label->valuestring) {
        strncpy(td->completion_progress_label, progress_label->valuestring,
                sizeof(td->completion_progress_label) - 1);
        td->completion_progress_label[sizeof(td->completion_progress_label) - 1] = '\0';
    }
}

// Counts the goals the template's completion rule requires and how many of them are done, into
// completion_goal_count / completion_goals_completed, plus completion_type_mask (which types the set
// spans, for the derived counter label). A goal is in the required set when its whole type is checked
// or it is listed individually, so a goal picked both ways counts once. Without any type or goal
// selected ("everything" or only the progress percentage) the counts stay 0.
static void tracker_compute_completion_counts(TemplateData *td, MC_Version version) {
    const RunCompletionRule *rule = &td->run_completion;
    td->completion_goal_count = 0;
    td->completion_goals_completed = 0;
    td->completion_type_mask = 0;
    if (!run_completion_has_goal_set(rule)) return;

    int total = 0, done = 0, mask = 0;
    auto take = [&](RunCompletionType type, bool is_done) {
        total++;
        mask |= 1 << type;
        if (is_done) done++;
    };
    auto take_parts = [&](int mask_bit, int parts_done, int parts_total) {
        if (parts_total <= 0) return;
        total += parts_total;
        mask |= mask_bit;
        done += parts_done < parts_total ? parts_done : parts_total;
    };
    for (int i = 0; i < td->advancement_count; i++) {
        const TrackableCategory *a = td->advancements[i];
        if (!a) continue;
        RunCompletionType type = a->is_recipe ? RC_TYPE_RECIPES : RC_TYPE_ADVANCEMENTS;
        if (rule->types[type] || rc_goal_listed(rule, RC_GOAL_ADVANCEMENT, a->root_name)) take(type, a->done);
        if (a->criteria_count > 0 && rc_goal_listed(rule, RC_GOAL_ADVANCEMENT_CRITERIA, a->root_name))
            take_parts(RC_MASK_CRITERIA, a->completed_criteria_count, a->criteria_progress_total);
    }
    for (int i = 0; i < td->stat_count; i++) {
        const TrackableCategory *s = td->stats[i];
        if (!s) continue;
        // Legacy hidden helper stats (<= 1.6.4) are not real goals, same as everywhere else.
        if (version <= MC_VERSION_1_6_4 && s->criteria_count == 1 && s->criteria[0] && s->criteria[0]->goal == 0)
            continue;
        if (s->is_post_run) continue;
        if (rule->types[RC_TYPE_STATS] || rc_goal_listed(rule, RC_GOAL_STAT, s->root_name))
            take(RC_TYPE_STATS, s->done);
        if (!s->is_single_stat_category && rc_goal_listed(rule, RC_GOAL_STAT_SUB_STATS, s->root_name))
            take_parts(RC_MASK_SUB_STATS, s->completed_criteria_count, s->criteria_progress_total);
    }
    for (int i = 0; i < td->unlock_count; i++) {
        const TrackableItem *u = td->unlocks[i];
        if (!u) continue;
        if (rule->types[RC_TYPE_UNLOCKS] || rc_goal_listed(rule, RC_GOAL_UNLOCK, u->root_name))
            take(RC_TYPE_UNLOCKS, u->done);
    }
    for (int i = 0; i < td->custom_goal_count; i++) {
        const TrackableItem *c = td->custom_goals[i];
        if (!c) continue;
        if (rule->types[RC_TYPE_CUSTOM] || rc_goal_listed(rule, RC_GOAL_CUSTOM, c->root_name))
            take(RC_TYPE_CUSTOM, c->done);
    }
    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        const MultiStageGoal *g = td->multi_stage_goals[i];
        if (!g) continue;
        if (rule->types[RC_TYPE_MULTISTAGE] || rc_goal_listed(rule, RC_GOAL_MULTISTAGE, g->root_name))
            take(RC_TYPE_MULTISTAGE, g->current_stage >= g->stage_count - 1);
    }
    for (int i = 0; i < td->counter_goal_count; i++) {
        const CounterGoal *c = td->counter_goals[i];
        if (!c) continue;
        if (rule->types[RC_TYPE_COUNTERS] || rc_goal_listed(rule, RC_GOAL_COUNTER, c->root_name))
            take(RC_TYPE_COUNTERS, c->done);
    }
    td->completion_goal_count = total;
    td->completion_goals_completed = done;
    td->completion_type_mask = mask;
}

const char *run_completion_derived_label(int type_mask, bool modern) {
    static const char *type_labels[RC_TYPE_COUNT] = {
        nullptr, "Recipes", "Stats", "Unlocks", "Custom", "MS-Goals", "Counters"
    };
    for (int i = 0; i < RC_TYPE_COUNT; i++) {
        if (type_mask != (1 << i)) continue;
        return (i == RC_TYPE_ADVANCEMENTS) ? (modern ? "Adv" : "Ach") : type_labels[i];
    }
    if (type_mask == RC_MASK_CRITERIA) return "Criteria";
    if (type_mask == RC_MASK_SUB_STATS) return "Sub-Stats";
    return "Goals";
}

bool tracker_progress_percent_shown(const TemplateData *td) {
    return td && td->total_progress_steps > 0 && (td->completion_goal_count == 0 || td->run_completion.progress);
}

const char *tracker_progress_percent_label(const TemplateData *td, const char *fallback) {
    if (!td) return fallback;
    const RunCompletionRule *rule = &td->run_completion;
    if (rule->progress && td->completion_goal_count == 0)
        return td->completion_label[0] != '\0' ? td->completion_label : fallback;
    if (td->completion_progress_label[0] != '\0') return td->completion_progress_label;
    return fallback;
}

bool tracker_run_meets_completion(const TemplateData *td) {
    if (!td) return false;
    const RunCompletionRule *rule = &td->run_completion;
    // Small epsilon so a target of e.g. 50.00% isn't missed by float rounding.
    const bool pct_met = td->overall_progress_percentage >= rule->percent - 0.001f;

    // The progress percentage picked as its own requirement, next to (or instead of) a goal set. Each
    // target only replaces its own part: the count target the goal set, the percentage target the
    // 100% progress. With both targets on, require_both decides between AND and OR.
    if (rule->progress) {
        const bool has_set = run_completion_has_goal_set(rule);
        // An empty set (every goal of a checked type was removed from the template) never completes.
        const bool set_done = !has_set || (td->completion_goal_count > 0 &&
                                           td->completion_goals_completed >= td->completion_goal_count);
        const bool use_count = rule->use_count && has_set;
        int needed = rule->count < td->completion_goal_count ? rule->count : td->completion_goal_count;
        const bool goals_met = use_count ? (td->completion_goal_count > 0 && td->completion_goals_completed >= needed)
                                         : set_done;
        const bool progress_met = rule->use_percent ? pct_met : td->overall_progress_percentage >= 100.0f;
        if (use_count && rule->use_percent && !rule->require_both) return goals_met || progress_met;
        return goals_met && progress_met;
    }

    // The rule's own "all of the required set is done" check. With nothing selected that is the
    // whole template: every advancement done and the progress at 100% (default behaviour).
    bool set_done;
    if (run_completion_requires_everything(rule)) {
        set_done = td->advancements_completed_count >= td->advancement_count &&
                   td->overall_progress_percentage >= 100.0f;
    } else {
        // An empty set (every goal of a checked type was removed from the template) never completes.
        set_done = td->completion_goal_count > 0 &&
                   td->completion_goals_completed >= td->completion_goal_count;
    }

    // The percentage target spans the whole template, so without the progress picked it only applies
    // to the "everything" rule; a required subset is measured by its own count (the editor greys the
    // target out then too).
    const bool use_percent = rule->use_percent && run_completion_requires_everything(rule);

    // No count / percent target active: the required set has to be done.
    if (!rule->use_count && !use_percent) return set_done;

    // A count target replaces "all of the set": it asks for `count` goals of it instead. With the
    // set meaning everything, the count runs over every goal in the template.
    int set_total, set_completed;
    if (run_completion_requires_everything(rule)) {
        set_total = td->advancement_count + td->stat_count + td->unlock_count + td->custom_goal_count +
                    td->multi_stage_goal_count + td->counter_goal_count;
        set_completed = td->advancements_completed_count + td->stats_completed_count +
                        td->unlocks_completed_count;
        for (int i = 0; i < td->custom_goal_count; i++)
            if (td->custom_goals[i] && td->custom_goals[i]->done) set_completed++;
        for (int i = 0; i < td->multi_stage_goal_count; i++) {
            const MultiStageGoal *g = td->multi_stage_goals[i];
            if (g && g->current_stage >= g->stage_count - 1) set_completed++;
        }
        for (int i = 0; i < td->counter_goal_count; i++)
            if (td->counter_goals[i] && td->counter_goals[i]->done) set_completed++;
    } else {
        set_total = td->completion_goal_count;
        set_completed = td->completion_goals_completed;
    }
    int needed = rule->count < set_total ? rule->count : set_total;
    const bool count_met = set_completed >= needed;

    if (rule->use_count && use_percent) {
        return rule->require_both ? (count_met && pct_met) : (count_met || pct_met);
    }
    return rule->use_count ? count_met : pct_met;
}

bool tracker_get_progress_counter(const TemplateData *td, MC_Version version, const char **label,
                                  int *done, int *total) {
    if (!td) return false;
    if (td->completion_goal_count > 0) {
        *label = td->completion_label[0] != '\0'
                     ? td->completion_label
                     : run_completion_derived_label(td->completion_type_mask, version >= MC_VERSION_1_12);
        *done = td->completion_goals_completed;
        *total = td->completion_goal_count;
        return true;
    }
    // Only the progress percentage is required, so the progress text shows only the percentage.
    if (td->run_completion.progress) return false;
    if (td->advancement_goal_count <= 0) return false;
    if (run_completion_requires_everything(&td->run_completion) && td->completion_label[0] != '\0')
        *label = td->completion_label;
    else
        *label = (version >= MC_VERSION_1_12) ? "Adv" : "Ach";
    *done = td->advancements_completed_count;
    *total = td->advancement_goal_count;
    return true;
}

// Post-run statistics are never complete. The stat update paths treat them like any other stat, so a
// manual completion stored from before the stat became post-run could still mark one done; this undoes
// that and takes it back out of the stat completion counts.
static void tracker_clear_post_run_completion(TemplateData *td) {
    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *cat = td->stats[i];
        if (!cat || !cat->is_post_run) continue;
        if (cat->done) td->stats_completed_count--;
        td->stats_completed_criteria_count -= cat->completed_criteria_count;
        cat->done = false;
        cat->is_manually_completed = false;
        cat->completed_criteria_count = 0;
        for (int j = 0; j < cat->criteria_count; j++) {
            if (!cat->criteria[j]) continue;
            cat->criteria[j]->done = false;
            cat->criteria[j]->is_manually_completed = false;
        }
    }
    if (td->stats_completed_count < 0) td->stats_completed_count = 0;
    if (td->stats_completed_criteria_count < 0) td->stats_completed_criteria_count = 0;
}

void tracker_calculate_overall_progress(Tracker *t, MC_Version version, const AppSettings *settings) {
    (void) settings;
    if (!t || !t->template_data) return; // || because we can't be sure if the template_data is initialized

    tracker_clear_post_run_completion(t->template_data);

    // Every update path ends here, so this is where a mirror stage picks up the numbers of the goal
    // it reflects, after that goal's own progress has settled.
    tracker_update_mirror_stages(t->template_data);

    // calculate the total number of "steps"
    int total_steps = 0;
    int completed_steps = 0;

    // Advancements & Recipes
    // Every recipe is one step
    for (int i = 0; i < t->template_data->advancement_count; i++) {
        TrackableCategory *adv = t->template_data->advancements[i];
        if (adv->is_recipe) {
            total_steps++; // A recipe is one step.
            if (adv->done) {
                completed_steps++;
            }
        } else {
            // A normal advancement's progress is based on group-collapsed criteria units.
            total_steps += adv->criteria_progress_total;
            completed_steps += adv->completed_criteria_count;
        }
    }

    // Stats:
    // - For multi-criteria stats, each criterion is a step.
    // - For single-criterion stats, the parent category itself is one step.
    // - For hidden helper stats for legacy versions ms-goals, they DON'T count towards the progress at all
    for (int i = 0; i < t->template_data->stat_count; i++) {
        TrackableCategory *stat_cat = t->template_data->stats[i];
        if (version <= MC_VERSION_1_6_4 && stat_cat->criteria_count == 1 && stat_cat->criteria[0]->goal == 0) {
            continue; // Skip hidden legacy stats
        }
        if (stat_cat->is_post_run) continue;
        total_steps += stat_cat->criteria_count;
        completed_steps += stat_cat->completed_criteria_count;
    }

    // Unlocks
    total_steps += t->template_data->unlock_count;
    completed_steps += t->template_data->unlocks_completed_count;

    // Custom goals
    total_steps += t->template_data->custom_goal_count;
    for (int i = 0; i < t->template_data->custom_goal_count; i++) {
        if (t->template_data->custom_goals[i]->done) completed_steps++;
    }

    // Multi-Stage Goals
    for (int i = 0; i < t->template_data->multi_stage_goal_count; i++) {
        total_steps += (t->template_data->multi_stage_goals[i]->stage_count - 1); // Final stage is not counted
        completed_steps += ms_cleared_stage_count(t->template_data->multi_stage_goals[i]);
    }

    // Counter Goals: only full completion (all linked goals done) counts as one step
    total_steps += t->template_data->counter_goal_count;
    for (int i = 0; i < t->template_data->counter_goal_count; i++) {
        if (t->template_data->counter_goals[i]->done) completed_steps++;
    }
    log_message(LOG_INFO, "[TRACKER] Total steps: %d, completed steps: %d\n", total_steps, completed_steps);

    // Store total steps
    t->template_data->total_progress_steps = total_steps;


    // Set 100% if no steps are found
    if (total_steps > 0) {
        t->template_data->overall_progress_percentage = ((float) completed_steps / (float) total_steps) * 100.0f;
    } else {
        // Default to 100% if no criteria, stats, unlocks, custom goals or stages
        t->template_data->overall_progress_percentage = 100.0f;
    }

    tracker_compute_completion_counts(t->template_data, version);

    // Freeze the IGT the first time the run reaches its completion criteria
    // (full 100% by default, or the template's own run completion rule).
    bool is_complete = tracker_run_meets_completion(t->template_data);
    if (is_complete && !t->template_data->run_completed) {
        t->template_data->run_completed = true;
        t->template_data->frozen_play_time_ticks = t->template_data->play_time_ticks;
    }
}

/**
 * @brief Pulls "final_igt" out of the head of a SpeedrunIGT record.json.
 *
 * The key sits in the first few lines of the file, so the whole record (which can carry large
 * timeline and advancement arrays) never has to be parsed. Returns false when the key is missing
 * from the chunk or when the number is cut off by the end of it, in which case the caller falls
 * back to a full JSON parse.
 *
 * @param head A NUL-terminated chunk from the start of the file.
 * @param out_ms Receives the final IGT in milliseconds.
 * @return True when a usable final IGT was extracted.
 */
static bool speedrunigt_parse_record_head(const char *head, long long *out_ms) {
    const char *igt = strstr(head, "\"final_igt\"");
    if (!igt) return false;

    igt = strchr(igt, ':');
    if (!igt) return false;
    igt++;

    char *end = nullptr;
    long long value = strtoll(igt, &end, 10);
    if (!end || end == igt || value <= 0) return false;

    // The number must be followed by a delimiter inside the chunk, otherwise it was truncated.
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
    if (*end != ',' && *end != '}') return false;

    *out_ms = value;
    return true;
}

/**
 * @brief Pulls a boolean flag out of the head of a SpeedrunIGT record.json.
 *
 * Same idea as speedrunigt_parse_record_head(): the flags sit near the start of the record, so the
 * whole file never has to be parsed. Returns false when the key is missing from the chunk or when
 * its value is cut off by the end of it, in which case the caller falls back to a full JSON parse.
 *
 * @param head A NUL-terminated chunk from the start of the file.
 * @param key The quoted key to look for, for example "\"is_completed\"".
 * @param out_value Receives the flag.
 * @return True when a usable value was extracted.
 */
static bool speedrunigt_parse_record_head_bool(const char *head, const char *key, bool *out_value) {
    const char *found = strstr(head, key);
    if (!found) return false;

    found = strchr(found, ':');
    if (!found) return false;
    found++;
    while (*found == ' ' || *found == '\t' || *found == '\n' || *found == '\r') found++;

    if (strncmp(found, "true", 4) == 0) {
        *out_value = true;
        return true;
    }
    if (strncmp(found, "false", 5) == 0) {
        *out_value = false;
        return true;
    }
    return false;
}

/**
 * @brief Reads the in-game time recorded by the SpeedrunIGT mod for the current world.
 *
 * SpeedrunIGT writes "<world>/speedrunigt/record.json" with a millisecond-precise "final_igt",
 * which is more accurate than the play time in the stats file (ticks only resolve to 50 ms).
 * Reading it is allowed by paragraph A.8.14 of the Minecraft Speedrunning rules. The mod rewrites
 * the record whenever the game saves and again when its own timer stops, so this is read on every
 * progress rebuild and the value simply follows the file.
 *
 * The record's "is_completed" flag comes along with it. It tells the two cases apart that the time
 * alone cannot: a record that simply hasn't been rewritten yet, and one the mod considers final
 * because its timer stopped.
 *
 * @param t The tracker, used for the saves path and current world name.
 * @param out_ms Receives the final IGT in milliseconds.
 * @param out_completed Receives the record's "is_completed" flag, false when the record has none.
 * @return True when a record with a usable final IGT was found.
 */
static bool tracker_read_speedrunigt_final_ms(const Tracker *t, long long *out_ms, bool *out_completed) {
    if (!t || !out_ms || !out_completed) return false;
    *out_completed = false;
    if (t->saves_path[0] == '\0' || t->world_name[0] == '\0') return false;

    char record_path[MAX_PATH_LENGTH * 2];
    snprintf(record_path, sizeof(record_path), "%s/%s/speedrunigt/record.json", t->saves_path, t->world_name);

    FILE *file = fopen(record_path, "rb");
    if (!file) return false; // SpeedrunIGT isn't installed, or hasn't written a record for this world

    // The mod writes a fixed header before any of the big arrays: "is_completed" on line 6 and
    // "final_igt" on line 13, with "world_name" as the only field that can grow. A kilobyte covers
    // that header several times over, so the rest of the record is never even read.
    char head[1024];
    size_t read_len = fread(head, 1, sizeof(head) - 1, file);
    fclose(file);
    head[read_len] = '\0';

    bool head_has_igt = speedrunigt_parse_record_head(head, out_ms);
    bool head_has_completed = speedrunigt_parse_record_head_bool(head, "\"is_completed\"", out_completed);
    if (head_has_igt && head_has_completed) return true;

    // A record that doesn't look like the mod's usual header (different key order, or a world name
    // long enough to push the keys out of the chunk): fall back to parsing the whole file.
    cJSON *record = cJSON_from_file(record_path);
    if (!record) return head_has_igt;

    bool success = head_has_igt;
    const cJSON *final_igt = cJSON_GetObjectItem(record, "final_igt");
    if (cJSON_IsNumber(final_igt) && final_igt->valuedouble > 0) {
        *out_ms = (long long) final_igt->valuedouble;
        success = true;
    }
    const cJSON *is_completed = cJSON_GetObjectItem(record, "is_completed");
    if (cJSON_IsBool(is_completed)) {
        *out_completed = cJSON_IsTrue(is_completed);
    }

    cJSON_Delete(record);
    return success;
}

/**
 * @brief Refreshes both IGT sources: SpeedrunIGT's record and a provisional frozen tick count.
 *
 * Called by every path that rebuilds progress from the save files. A run that completes on a
 * live Hermes event freezes against the play time of the PREVIOUS save, because Hermes events
 * carry no IGT. The first save afterwards (the run-ending pause) reports a higher play time,
 * which is the real final time. Re-reads of an unchanged file report the same play time and are
 * ignored, so the value only ever moves once.
 *
 * SpeedrunIGT's millisecond-precise IGT is also picked up here, whenever the mod's record.json
 * exists. It is re-read on every rebuild, because the mod rewrites the record on each game save
 * and again when its own timer stops, and it then replaces the tick count for every IGT display
 * (live and frozen alike). Without the mod, the tick counts are used as before.
 *
 * The mod's timer can stop before the tracked template is complete (a different category, for
 * example). That shows up as a game save whose play time moved on while final_igt didn't, and the
 * display falls back to the stats file from there, freezing on it as usual when the run completes.
 * A record.json that moves again (or a world change) hands the display straight back to the mod.
 *
 * When the mod's timer stops on a run the tracked template counts as complete too, the record says
 * so with "is_completed": true and its final_igt is the run's real final time. That time is then
 * held from the moment the record reports it, instead of waiting for the next game save to freeze
 * on a play time that has already moved past the end of the run. Until the record says it is
 * completed, the display keeps following the mod as usual.
 */
static void tracker_refresh_igt(Tracker *t, const AppSettings *settings) {
    if (!t || !t->template_data) return;
    TemplateData *td = t->template_data;

    long long igt_ms = 0;
    bool record_completed = false;
    if (!tracker_read_speedrunigt_final_ms(t, &igt_ms, &record_completed)) {
        // No record for this world: nothing to follow and nothing to stall on.
        if (td->speedrunigt_ms > 0) {
            log_message(LOG_INFO, "[TRACKER] SpeedrunIGT record gone, falling back to the stats play time.\n");
        }
        t->speedrunigt_last_ms = 0;
        t->speedrunigt_last_save_ticks = td->play_time_ticks;
        t->speedrunigt_stalled = false;
        t->speedrunigt_final = false;
        td->speedrunigt_ms = 0;
    } else {
        if (igt_ms != t->speedrunigt_last_ms) {
            // The mod's timer moved, so follow it (again).
            if (t->speedrunigt_stalled) {
                log_message(LOG_INFO, "[TRACKER] SpeedrunIGT record moved again, using its IGT.\n");
            } else if (t->speedrunigt_last_ms == 0) {
                log_message(LOG_INFO, "[TRACKER] SpeedrunIGT record found, using its IGT (%lld ms).\n", igt_ms);
            }
            t->speedrunigt_stalled = false;
            t->speedrunigt_final = false; // A record that moves again is not a final time
            t->speedrunigt_last_ms = igt_ms;
            t->speedrunigt_last_save_ticks = td->play_time_ticks;
        } else if (!t->speedrunigt_final && td->play_time_ticks > t->speedrunigt_last_save_ticks) {
            // A game save landed without record.json moving: the mod stopped its own timer.
            if (!t->speedrunigt_stalled) {
                log_message(LOG_INFO,
                            "[TRACKER] SpeedrunIGT timer stopped at %lld ms while the run continues, "
                            "falling back to the stats play time.\n", igt_ms);
            }
            t->speedrunigt_stalled = true;
            t->speedrunigt_last_save_ticks = td->play_time_ticks;
        }

        // The mod finished ITS run and the tracked template counts as complete too, so this record
        // carries the run's final time and it is held from here on, instead of waiting for the next
        // game save. Only latch it while the timer is supposed to freeze at all, and never once the
        // mod's timer was found stopped on a run that kept going: that case belongs to the stats
        // file, which freezes on the play time of the next save as usual.
        if (record_completed && td->run_completed && settings && settings->igt_freeze_on_completion &&
            !t->speedrunigt_stalled) {
            if (!t->speedrunigt_final) {
                log_message(LOG_INFO,
                            "[TRACKER] SpeedrunIGT reported a completed run, freezing the IGT at %lld ms.\n",
                            igt_ms);
            }
            t->speedrunigt_final = true;
            td->frozen_ticks_pending = false; // The final time is known, no game save has to confirm it
        } else if (t->speedrunigt_final && !(settings && settings->igt_freeze_on_completion)) {
            // Freezing was turned off again, so let the timers carry on from the stats file.
            t->speedrunigt_final = false;
        }

        td->speedrunigt_ms = t->speedrunigt_stalled ? 0 : igt_ms;
    }

    if (!td->frozen_ticks_pending) return;
    if (td->play_time_ticks > td->frozen_play_time_ticks) {
        td->frozen_play_time_ticks = td->play_time_ticks;
        td->frozen_ticks_pending = false;
    }
}

/**
 * @brief Frees an array of TrackableItem pointers.
 *
 * This is used in tracker_free_template_data(). Used for unlocks and custom goals.
 *
 * @param items The array of TrackableItem pointers to be freed.
 * @param count The number of elements in the array.
 */
static void free_trackable_items(TrackableItem **items, int count) {
    if (!items) return;
    for (int i = 0; i < count; i++) {
        if (items[i]) {
            // Free linked goals for stat auto-completion
            if (items[i]->linked_goals) {
                free(items[i]->linked_goals);
                items[i]->linked_goals = nullptr;
            }
            free(items[i]->calc);
            free(items[i]);
            items[i] = nullptr;
        }
    }
    free(items);
    items = nullptr;
}

/**
 * @brief Frees an array of TrackableCategory pointers. Frees advancements and stats.
 *
 * Used within tracker_free_template_data().
 *
 * @param categories TrackableCategory array
 * @param count Number of categories
 */
static void free_trackable_categories(TrackableCategory **categories, int count) {
    if (!categories) return;
    for (int i = 0; i < count; i++) {
        if (categories[i]) {
            // First, free the inner criteria array using the other helper
            free_trackable_items(categories[i]->criteria, categories[i]->criteria_count);

            // Free linked goals for stat auto-completion
            if (categories[i]->linked_goals) {
                free(categories[i]->linked_goals);
                categories[i]->linked_goals = nullptr;
            }

            // Then free the category itself
            free(categories[i]);
            categories[i] = nullptr;
        }
    }
    free(categories);
    categories = nullptr;
}

/**
 * @brief Frees an array of MultiStageGoal pointers, including their nested stages.
 * @param goals The array of MultiStageGoal pointers to be freed.
 * @param count The number of elements in the array.
 */
static void free_multi_stage_goals(MultiStageGoal **goals, int count) {
    if (!goals) return;
    for (int i = 0; i < count; i++) {
        MultiStageGoal *goal = goals[i];
        if (goal) {
            // Free the sub-goals first
            if (goal->stages) {
                for (int j = 0; j < goal->stage_count; j++) {
                    // Check if the pointer is valid before freeing
                    if (goal->stages[j]) {
                        // Free linked goals for stage auto-completion
                        if (goal->stages[j]->linked_goals) {
                            free(goal->stages[j]->linked_goals);
                            goal->stages[j]->linked_goals = nullptr;
                        }
                        free(goal->stages[j]);
                        goal->stages[j] = nullptr;
                    }
                }
                free(goal->stages); // Then free the array of pointers
                goal->stages = nullptr;
            }
            free(goal); // Finally, free the parent goal struct
            goals[i] = nullptr; // Nullify the pointer IN THE ARRAY
        }
    }
    free(goals); // Free the top-level array of goal pointers
    goals = nullptr;
}


/**
 * @brief Frees all dynamically allocated memory within a TemplateData struct. Multi-stage goals are freed here.
 *
 * To avoid memory leaks when switching templates during runtime.
 * It only frees the CONTENT of the TemplateData NOT the TemplateData itself.
 *
 * @param td A pointer to the TemplateData to be freed.
 */
static void tracker_free_template_data(TemplateData *td) {
    if (!td) return;

    // The description lookup is keyed by the goals that are going away, so it goes with them. A
    // successful reload rebuilds it; a failed one must not leave the previous template's text
    // behind to surface under a same-named goal in the next.
    s_goal_descriptions.clear();


    // Free categories
    if (td->advancements) {
        free_trackable_categories(td->advancements, td->advancement_count);
    }

    if (td->stats) {
        free_trackable_categories(td->stats, td->stat_count);
    }

    if (td->unlocks) {
        free_trackable_items(td->unlocks, td->unlock_count);
    }

    // Free custom goal data
    if (td->custom_goals) {
        free_trackable_items(td->custom_goals, td->custom_goal_count);
    }

    // Free multi-stage goals data
    if (td->multi_stage_goals) {
        free_multi_stage_goals(td->multi_stage_goals, td->multi_stage_goal_count);
    }

    // Free counter goals data
    if (td->counter_goals) {
        for (int i = 0; i < td->counter_goal_count; i++) {
            if (td->counter_goals[i]) {
                free(td->counter_goals[i]->linked_goals);
                free(td->counter_goals[i]);
            }
        }
        free(td->counter_goals);
    }

    // Free decoration elements
    if (td->decorations) {
        for (int i = 0; i < td->decoration_count; i++) {
            if (td->decorations[i]) {
                free(td->decorations[i]->linked_goals);
            }
            free(td->decorations[i]);
        }
        free(td->decorations);
    }

    run_completion_free(&td->run_completion);
    free(td->overlay_name_pool);

    td->advancements = nullptr;
    td->stats = nullptr;
    td->unlocks = nullptr;
    td->custom_goals = nullptr;
    td->multi_stage_goals = nullptr;
    td->counter_goals = nullptr;
    td->decorations = nullptr;

    // Zero out the entire struct to reset all pointers and counts safely.
    memset(td, 0, sizeof(TemplateData));
}


// ----------------------------------------- END OF STATIC FUNCTIONS -----------------------------------------

// START OF NON-STATIC FUNCTIONS ------------------------------------

// The frame an animated icon is on right now, or the static texture when the goal has no .gif.
// Timed off SDL_GetTicks like the tracker's own GIF selection, so both animate in step.
SDL_Texture *goal_icon_frame_texture(SDL_Texture *tex, const AnimatedTexture *anim) {
    if (anim && anim->frame_count > 0) {
        if (anim->delays && anim->total_duration > 0) {
            Uint32 elapsed = (Uint32) (SDL_GetTicks() % anim->total_duration);
            Uint32 sum = 0;
            for (int i = 0; i < anim->frame_count; i++) {
                sum += anim->delays[i];
                if (elapsed < sum) return anim->frames[i];
            }
        }
        return anim->frames[0];
    }
    return tex;
}

// Height of one icon row, so the list clipper can skip rows without measuring them.
float goal_icon_row_height() {
    return ImGui::GetTextLineHeight() * 1.5f + ImGui::GetStyle().ItemSpacing.y;
}

// One goal row inside a goal-selection combo (Compact overlay settings, editor Run Completion tab):
// the goal's icon on the left, its text to the right.
// A full-width Selectable is the only layout item, so a click anywhere on the row (icon included)
// toggles it and the cursor advances normally; the icon and text are painted on top through the draw
// list, which keeps them out of the layout entirely (cursor rewinding here would extend the popup's
// bounds and trip ImGui's SetCursorPos error check). `id` only has to be unique within one combo (a
// root_name is), since each combo is its own popup.
bool goal_icon_selectable(const char *id, const char *text, bool selected,
                         SDL_Texture *tex, const AnimatedTexture *anim) {
    const float ico = ImGui::GetTextLineHeight() * 1.5f;
    const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
    char sel_id[320];
    snprintf(sel_id, sizeof(sel_id), "##%s", id);
    const ImVec2 row_min = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::Selectable(sel_id, selected, ImGuiSelectableFlags_NoAutoClosePopups,
                                     ImVec2(0.0f, ico));
    if (ImGui::IsItemVisible()) {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        SDL_Texture *draw_tex = goal_icon_frame_texture(tex, anim);
        if (draw_tex)
            dl->AddImage((ImTextureID) draw_tex, row_min, ImVec2(row_min.x + ico, row_min.y + ico));
        // Goals with no icon keep the same text column, so the names stay lined up.
        dl->AddText(ImVec2(row_min.x + ico + gap, row_min.y + (ico - ImGui::GetTextLineHeight()) * 0.5f),
                    ImGui::GetColorU32(ImGuiCol_Text), text);
    }
    return clicked;
}

SDL_Texture *load_texture_with_scale_mode(SDL_Renderer *renderer, const char *path, SDL_ScaleMode scale_mode) {
    if (path == nullptr || path[0] == '\0') {
        log_message(LOG_ERROR, "[TRACKER - TEXTURE LOAD] Invalid path for texture: %s\n", path);
        return nullptr;
    }

    // Load original surfaces
    SDL_Surface *loaded_surface = IMG_Load(path);
    if (!loaded_surface) {
        log_message(LOG_ERROR, "[TRACKER - TEXTURE LOAD] Failed to load image %s: %s\n", path, SDL_GetError());
        return nullptr;
    }

    // Convert the surface to a consistent format that supports alpha blending
    // Create a new surface with a standard 32-bit RGBA pixel format
    SDL_Surface *formatted_surface = SDL_CreateSurface(loaded_surface->w, loaded_surface->h, SDL_PIXELFORMAT_RGBA32);
    if (formatted_surface) {
        // Copy the pixels from the loaded surface to the new, correctly formatted surface
        SDL_BlitSurface(loaded_surface, nullptr, formatted_surface, nullptr);
    }

    // We are done with the original surface, free it
    SDL_DestroySurface(loaded_surface);

    if (!formatted_surface) {
        log_message(LOG_ERROR, "[TRACKER - TEXTURE LOAD] Failed to create formatted surface for image %s: %s\n", path,
                    SDL_GetError());
        return nullptr;
    }

    SDL_Texture *new_texture = SDL_CreateTextureFromSurface(renderer, formatted_surface);
    SDL_DestroySurface(formatted_surface); // Clean up the surface after creating the texture
    if (!new_texture) {
        log_message(LOG_ERROR, "[TRACKER - TEXTURE LOAD] Failed to create texture from surface %s: %s\n", path,
                    SDL_GetError());
        return nullptr;
    }

    // Explicitly enable blending for the texture
    SDL_SetTextureBlendMode(new_texture, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(new_texture, scale_mode);
    return new_texture;
}

SDL_Texture *get_texture_from_cache(SDL_Renderer *renderer, TextureCacheEntry **cache, int *cache_count,
                                    int *cache_capacity, const char *path, SDL_ScaleMode scale_mode) {
    if (path == nullptr || path[0] == '\0') return nullptr;

    // Check if the texture is already in the cache
    for (int i = 0; i < *cache_count; i++) {
        if (strcmp((*cache)[i].path, path) == 0) {
            return (*cache)[i].texture;
        }
    }

    // If not in cache, load it
    SDL_Texture *new_texture = load_texture_with_scale_mode(renderer, path, scale_mode);
    if (!new_texture) {
        return nullptr; // Loading failed.
    }

    // Add the new texture to the cache
    if (*cache_count >= *cache_capacity) {
        int new_capacity = *cache_capacity == 0 ? 16 : *cache_capacity * 2;
        TextureCacheEntry *new_cache_ptr = (TextureCacheEntry *) realloc(
            *cache, new_capacity * sizeof(TextureCacheEntry));
        if (!new_cache_ptr) {
            log_message(LOG_ERROR, "[CACHE] Failed to reallocate texture cache!\n");
            SDL_DestroyTexture(new_texture);
            return nullptr;
        }
        *cache = new_cache_ptr;
        *cache_capacity = new_capacity;
    }

    // Add to cache
    TextureCacheEntry *entry = &(*cache)[*cache_count];
    strncpy(entry->path, path, MAX_PATH_LENGTH - 1);
    entry->path[MAX_PATH_LENGTH - 1] = '\0'; // Ensure null-termination
    entry->texture = new_texture;

    // OPTIMIZATION: Compute the hash now and store it, so we don't have to read the disk later
    entry->file_hash = compute_file_hash(path);

    (*cache_count)++;

    return new_texture;
}


void free_animated_texture(AnimatedTexture *anim) {
    if (!anim) return;
    for (int i = 0; i < anim->frame_count; i++) {
        if (anim->frames[i]) {
            SDL_DestroyTexture(anim->frames[i]);
        }
    }
    free(anim->frames);
    anim->frames = nullptr;
    free(anim->delays);
    anim->delays = nullptr;
    free(anim);
    anim = nullptr;
}

AnimatedTexture *get_animated_texture_from_cache(SDL_Renderer *renderer, AnimatedTextureCacheEntry **cache,
                                                 int *cache_count, int *cache_capacity, const char *path,
                                                 SDL_ScaleMode scale_mode) {
    if (path == nullptr || path[0] == '\0') return nullptr;

    // 1. Check if the animation is already in the cache.
    for (int i = 0; i < *cache_count; i++) {
        if (strcmp((*cache)[i].path, path) == 0) {
            return (*cache)[i].anim;
        }
    }

    // 2. If not in cache, load it.
    AnimatedTexture *new_anim = load_animated_gif(renderer, path, scale_mode);
    if (!new_anim) return nullptr;

    // 3. Add the new animation to the cache.
    if (*cache_count >= *cache_capacity) {
        int new_capacity = *cache_capacity == 0 ? 8 : *cache_capacity * 2;
        AnimatedTextureCacheEntry *new_cache_ptr = (AnimatedTextureCacheEntry *) realloc(
            *cache, new_capacity * sizeof(AnimatedTextureCacheEntry));
        if (!new_cache_ptr) {
            log_message(LOG_ERROR, "[CACHE] Failed to reallocate animation cache!\n");
            free_animated_texture(new_anim);
            return nullptr;
        }
        *cache = new_cache_ptr;
        *cache_capacity = new_capacity;
    }

    // Add to cache
    AnimatedTextureCacheEntry *entry = &(*cache)[*cache_count];
    strncpy(entry->path, path, MAX_PATH_LENGTH - 1);
    entry->path[MAX_PATH_LENGTH - 1] = '\0'; // Ensure null-termination
    entry->anim = new_anim;

    // OPTIMIZATION: Compute hash on load
    entry->file_hash = compute_file_hash(path);

    (*cache_count)++;

    return new_anim;
}

bool tracker_new(Tracker **tracker, AppSettings *settings) {
    // Allocate memory for the tracker itself
    // Calloc assures null initialization
    *tracker = (Tracker *) calloc(1, sizeof(Tracker));

    if (*tracker == nullptr) {
        log_message(LOG_ERROR, "[TRACKER] Failed to allocate memory for tracker.\n");
        return false;
    }

    Tracker *t = *tracker;

    // Explicitly construct HermesRotator (calloc doesn't call its constructor)
    new(&t->hermes_rotator) HermesRotator();
    t->hermes_log_path[0] = '\0';
    t->hermes_file_offset = 0;
    t->hermes_active = false;
    t->hermes_world_name[0] = '\0';
    t->hermes_wants_ipc_flush = false;
    t->hermes_coop_stat_cache = new std::unordered_map<std::string, int>();
    t->calc_player_store = new CalcPlayerStore();
    t->hermes_live_stats = new std::unordered_map<std::string, double>();
    t->hermes_adv_file_mtime_ms = 0;
    t->hermes_adv_mtime_by_uuid = new std::unordered_map<std::string, uint64_t>();

    // Initialize notes state
    t->notes_window_open = false;
    t->notes_buffer[0] = '\0';
    t->notes_path[0] = '\0'; // Initialize the new notes path
    t->search_buffer[0] = '\0';
    t->focus_search_box_requested = false;
    t->focus_tc_search_box = false; // CURRENTLY UNUSED
    t->selected_coop_player_idx = -1; // Default: "All Players" (merged view)
    t->selected_coop_ghost_idx = -1;
    t->selected_coop_ghost_uuid[0] = '\0';
    t->is_temp_creator_focused = false;
    t->is_settings_focused = false;
    t->is_notes_focused = false;
    t->notes_widget_id_counter = 0;

    for (int i = 0; i < MAX_COOP_PLAYERS; i++) {
        t->coop_player_snapshots[i] = nullptr;
        t->coop_player_snapshot_sizes[i] = 0;
    }
    t->coop_merged_snapshot = nullptr;
    t->coop_merged_snapshot_size = 0;
    t->coop_view_dirty = 0;
    t->coop_recv_resync_needed = 0;
    for (int i = 0; i < MAX_COOP_PLAYERS + 1; i++) {
        t->coop_latched_run_completed[i] = false;
        t->coop_latched_frozen_ticks[i] = 0;
        t->coop_latched_frozen_pending[i] = false;
    }
    t->speedrunigt_last_ms = 0;
    t->speedrunigt_last_save_ticks = 0;
    t->speedrunigt_stalled = false;
    t->speedrunigt_final = false;


    // Explicitly initialize all members
    t->window = nullptr;
    t->renderer = nullptr;
    t->template_data = nullptr;

    // Initialize texture cache
    t->texture_cache = nullptr;
    t->texture_cache_count = 0;
    t->texture_cache_capacity = 0;
    t->anim_cache = nullptr;
    t->anim_cache_count = 0;
    t->anim_cache_capacity = 0;

    // Initialize all string buffers to empty strings
    t->advancement_template_path[0] = '\0';
    t->lang_path[0] = '\0';
    t->saves_path[0] = '\0';
    t->world_name[0] = '\0';
    t->advancements_path[0] = '\0';
    t->unlocks_path[0] = '\0';
    t->stats_path[0] = '\0';

    t->legacy_player_snapshots = new std::unordered_map<std::string, PlayerLegacySnapshot>();
    t->stat_stage_baselines = new std::unordered_map<std::string, StatStageBaseline>();

    // Initialize camera and zoom from settings.json
    t->camera_offset = ImVec2(settings->view_pan_x, settings->view_pan_y);
    t->zoom_level = (settings->view_zoom > TRACKER_ZOOM_MIN) ? settings->view_zoom : 1.0f;
    // A hand-edited settings.json could hold a level past the top of the range, which the wheel and
    // the Zoom slider both refuse to produce.
    if (t->zoom_level > TRACKER_ZOOM_MAX) t->zoom_level = TRACKER_ZOOM_MAX;
    t->layout_locked = settings->view_locked;
    t->camera_locked = settings->view_camera_locked;
    t->sweep_enabled = settings->view_sweep_enabled;
    t->locked_layout_width = (settings->view_locked_width > 0.0f) ? settings->view_locked_width : 0.0f;

    // Initialize time since last update
    t->time_since_last_update = 0.0f;

    // Initialize SDL components for the tracker
    if (!tracker_init_sdl(t, settings)) {
        free(t);
        t = nullptr;
        *tracker = nullptr;
        tracker = nullptr;
        return false;
    }

    // Initialize SDL_ttf
    char font_path[MAX_PATH_LENGTH];
    snprintf(font_path, sizeof(font_path), "%s/fonts/Minecraft.ttf", get_resources_path());
    if (!path_exists(font_path)) {
        // Seeding into the writable data dir never ran or failed; the shipped copy always exists.
        // Without this the tracker would refuse to start rather than fall back.
        snprintf(font_path, sizeof(font_path), "%s/fonts/Minecraft.ttf", get_application_dir());
    }
    t->minecraft_font = TTF_OpenFont(font_path, 24);
    if (!t->minecraft_font) {
        log_message(
            LOG_ERROR,
            "[TRACKER] Failed to load Minecraft font: %s\n",
            SDL_GetError());
        tracker_free(tracker, settings);
        return false;
    }

    // Load global background textures
    tracker_reload_background_textures(t, settings);

    // Check if loading (including fallbacks) failed for any background
    if ((!t->adv_bg && !t->adv_bg_anim) ||
        (!t->adv_bg_half_done && !t->adv_bg_half_done_anim) ||
        (!t->adv_bg_done && !t->adv_bg_done_anim)) {
        log_message(LOG_ERROR, "[TRACKER] CRITICAL: Failed to load default background textures as fallback.\n");
        tracker_free(tracker, settings);
        return false; // Critical failure if defaults also fail
    }

    // Allocate the main data container
    t->template_data = (TemplateData *) calloc(1, sizeof(TemplateData));
    if (!t->template_data) {
        log_message(LOG_ERROR, "[TRACKER] Failed to allocate memory for template data.\n");
        tracker_free(tracker, settings);
        return false;
    }

    // Ensure snapshot world name is initially empty
    t->template_data->snapshot_world_name[0] = '\0';
    t->template_data->snapshot_world_name[0] = '\0';

    // Initialize paths (also during runtime)
    tracker_reinit_paths(t, settings);

    // Parse the advancement template JSON file and check for critical failure
    if (!tracker_load_and_parse_data(t, settings)) {
        tracker_free(tracker, settings);
        return false;
    }

    return true; // Success
}

void tracker_events(Tracker *t, SDL_Event *event, bool *is_running, bool *settings_opened) {
    switch (event->type) {
        // This should be handled in the global event handler
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED: {
            // Check for unsaved changes or active lobby before quitting
            CoopNetState quit_net_state = g_coop_ctx ? coop_net_get_state(g_coop_ctx) : COOP_NET_IDLE;
            bool quit_lobby_active = (quit_net_state == COOP_NET_LISTENING || quit_net_state == COOP_NET_CONNECTED
                                      || quit_net_state == COOP_NET_CONNECTING);
            if (t && (t->settings_has_unsaved_changes || t->template_editor_has_unsaved_changes || quit_lobby_active)) {
                t->quit_requested = true;
            } else {
                *is_running = false;
            }
        }
        break;

        case SDL_EVENT_KEY_DOWN:
            if (event->key.repeat == 0) {
                // If any popup is open, block all subsequent hotkeys handled here.
                if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) {
                    break;
                }

                // Do not process tracker-specific hotkeys if an ImGui item is active.
                if (ImGui::IsAnyItemActive()) {
                    break;
                }
                switch (event->key.scancode) {
                    case SDL_SCANCODE_ESCAPE:
                        // printf("[TRACKER] Escape key pressed in tracker: Opening settings window now.\n");
                        // Open settings window, TOGGLE settings_opened
                        *settings_opened = !(*settings_opened);
                        break;
                    // Locking the layout used to live here on a hardcoded SPACE. It is an
                    // Advancely shortcut now (Settings > Hotkeys, "Tracker Window"), handled with
                    // the other View menu toggles in handle_global_events().
                    // Window move/resize events are handled in main.c
                    default:
                        break;
                }
            }
            break;
        default:
            break;
    }
}

// -------------------------------------------- CO-OP MERGE HELPERS --------------------------------------------

/**
 * @brief Resets all progress fields in TemplateData to zero/false before co-op merge.
 */
static void coop_reset_template_progress(Tracker *t, TemplateData *td) {
    // A new merge pass: entries stamped with an older cycle belong to players who are no longer
    // contributing, so they stop counting towards a stage without being forgotten.
    t->coop_merge_cycle++;

    td->advancements_completed_count = 0;
    td->completed_criteria_count = 0;
    td->stats_completed_count = 0;
    td->stats_completed_criteria_count = 0;
    td->unlocks_completed_count = 0;
    td->play_time_ticks = 0;
    td->frozen_play_time_ticks = 0;
    td->run_completed = false;
    td->speedrunigt_ms = 0;
    td->overall_progress_percentage = 0.0f;
    // frozen_ticks_pending is deliberately NOT cleared: a Hermes-completed run sets it outside
    // the merge cycle, and it has to survive this reset to reach the per-view latch below.

    for (int i = 0; i < td->advancement_count; i++) {
        TrackableCategory *adv = td->advancements[i];
        adv->done = false;
        adv->all_template_criteria_met = false;
        adv->completed_criteria_count = 0;
        adv->first_contributor_uuid[0] = '\0';
        // Clear any stale assignment; only the All-Players merge re-stamps it after
        // this reset, so single-player views never inherit an owner and skip merges.
        adv->assigned_owner_uuid[0] = '\0';
        for (int j = 0; j < adv->criteria_count; j++) {
            adv->criteria[j]->done = false;
        }
    }

    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *stat_cat = td->stats[i];
        stat_cat->done = false;
        stat_cat->completed_criteria_count = 0;
        stat_cat->manual_completer_uuid[0] = '\0';
        for (int j = 0; j < stat_cat->criteria_count; j++) {
            stat_cat->criteria[j]->progress = 0;
            stat_cat->criteria[j]->done = false;
            stat_cat->criteria[j]->highest_contributor_uuid[0] = '\0';
            stat_cat->criteria[j]->manual_completer_uuid[0] = '\0';
            if (CalcStat *calc = stat_cat->criteria[j]->calc) {
                for (int k = 0; k < calc->ingredient_count; k++) calc->ingredients[k].value = 0.0;
            }
        }
    }

    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        td->multi_stage_goals[i]->current_stage = 0;
        for (int j = 0; j < td->multi_stage_goals[i]->stage_count; j++) {
            td->multi_stage_goals[i]->stages[j]->current_stat_progress = 0;
            td->multi_stage_goals[i]->stages[j]->coop_completed = false;
            td->multi_stage_goals[i]->stages[j]->game_trigger_met = false;
            td->multi_stage_goals[i]->stages[j]->satisfied = false;
            td->multi_stage_goals[i]->stages[j]->stat_counting = false;
        }
    }
}

// Decision for a complex advancement in the All-Players merge when the current
// player's data is being applied:
//   ASSIGN_NORMAL = unassigned, use the default "most criteria wins" rule
//   ASSIGN_TAKE   = assigned to this player, adopt their state directly
//   ASSIGN_SKIP   = assigned to another player, this player contributes nothing
enum CoopAssignRole { ASSIGN_NORMAL, ASSIGN_TAKE, ASSIGN_SKIP };

static CoopAssignRole coop_assignment_role(const TrackableCategory *adv, const char *player_uuid) {
    if (!adv || adv->assigned_owner_uuid[0] == '\0') return ASSIGN_NORMAL;
    if (player_uuid && player_uuid[0] != '\0' &&
        strcmp(player_uuid, adv->assigned_owner_uuid) == 0) {
        return ASSIGN_TAKE;
    }
    return ASSIGN_SKIP;
}

/**
 * @brief Merges one player's advancement data into TemplateData (accumulative).
 *
 * - Simple advancements (no criteria): OR across players — done if any player completed
 * - Complex advancements (has criteria): track the player with the most criteria completed,
 *   unless the advancement is assigned to a specific player (then only that player counts)
 *
 * Works for both modern advancements (1.12+) and mid-era achievements (1.7-1.11.2).
 */
static void coop_merge_advancements_modern(TemplateData *td, const cJSON *player_adv_json,
                                           const char *player_uuid) {
    if (!player_adv_json) return;

    for (int i = 0; i < td->advancement_count; i++) {
        TrackableCategory *adv = td->advancements[i];

        cJSON *player_entry = cJSON_GetObjectItem(player_adv_json, adv->root_name);
        if (!player_entry) continue;

        bool game_is_done = cJSON_IsTrue(cJSON_GetObjectItem(player_entry, "done"));

        if (adv->criteria_count == 0) {
            // Simple advancement: OR across players. First-completer (in roster
            // iteration order) is stamped for the "All Players" face render.
            if (game_is_done) {
                if (!adv->done && player_uuid && player_uuid[0] != '\0' &&
                    adv->first_contributor_uuid[0] == '\0') {
                    strncpy(adv->first_contributor_uuid, player_uuid,
                            sizeof(adv->first_contributor_uuid) - 1);
                    adv->first_contributor_uuid[sizeof(adv->first_contributor_uuid) - 1] = '\0';
                }
                adv->done = true;
                adv->all_template_criteria_met = true;
            }
        } else {
            // Complex advancement: track player with most criteria (or the assigned owner)
            CoopAssignRole role = coop_assignment_role(adv, player_uuid);
            if (role == ASSIGN_SKIP) continue; // assigned to someone else

            cJSON *player_criteria = cJSON_GetObjectItem(player_entry, "criteria");
            std::vector<char> player_flags(adv->criteria_count, 0);
            if (player_criteria) {
                for (int j = 0; j < adv->criteria_count; j++) {
                    player_flags[j] = cJSON_HasObjectItem(player_criteria, adv->criteria[j]->root_name) ? 1 : 0;
                }
            }
            // Compare players on group-collapsed counts so grouping is respected in coop "highest" mode.
            int this_player_count = tracker_count_groups_from_flags(
                adv, player_flags.empty() ? nullptr : player_flags.data());

            // Adopt this player's state when assigned to them (ASSIGN_TAKE), or when
            // unassigned and they have more progress units than the current best.
            // Strict-greater means ties keep the current leader (= lowest roster index,
            // since callers iterate players in order).
            if (role == ASSIGN_TAKE || this_player_count > adv->completed_criteria_count) {
                // Overwrite criteria done flags with this player's state, then collapse to groups.
                for (int j = 0; j < adv->criteria_count; j++) {
                    adv->criteria[j]->done = player_flags[j];
                }
                adv->completed_criteria_count = tracker_collapse_advancement_groups(adv);
                adv->all_template_criteria_met = (adv->completed_criteria_count >= adv->criteria_progress_total);
                adv->done = game_is_done || adv->all_template_criteria_met;
                if (player_uuid && player_uuid[0] != '\0') {
                    strncpy(adv->first_contributor_uuid, player_uuid,
                            sizeof(adv->first_contributor_uuid) - 1);
                    adv->first_contributor_uuid[sizeof(adv->first_contributor_uuid) - 1] = '\0';
                }
            } else if (game_is_done && !adv->done) {
                // Even if another player had more criteria, if this player fully completed it, mark done
                adv->done = true;
                adv->all_template_criteria_met = true;
            }
        }
    }
}

/**
 * @brief Merges one player's mid-era achievement data into TemplateData (accumulative).
 * Mid-era (1.7-1.11.2): achievements are in a flat JSON with value/progress fields.
 */
static void coop_merge_achievements_mid(TemplateData *td, const cJSON *player_stats_json,
                                        const char *player_uuid) {
    if (!player_stats_json) return;

    for (int i = 0; i < td->advancement_count; i++) {
        TrackableCategory *ach = td->advancements[i];

        cJSON *ach_entry = cJSON_GetObjectItem(player_stats_json, ach->root_name);
        if (!ach_entry) continue;

        // Determine if this player has it done
        bool game_is_done = false;
        if (cJSON_IsNumber(ach_entry)) {
            game_is_done = (ach_entry->valueint >= 1);
        } else if (cJSON_IsObject(ach_entry)) {
            cJSON *value_item = cJSON_GetObjectItem(ach_entry, "value");
            game_is_done = (cJSON_IsNumber(value_item) && value_item->valueint >= 1);
        }

        if (ach->criteria_count == 0) {
            // Simple achievement: OR across players
            if (game_is_done) {
                if (!ach->done && player_uuid && player_uuid[0] != '\0' &&
                    ach->first_contributor_uuid[0] == '\0') {
                    strncpy(ach->first_contributor_uuid, player_uuid,
                            sizeof(ach->first_contributor_uuid) - 1);
                    ach->first_contributor_uuid[sizeof(ach->first_contributor_uuid) - 1] = '\0';
                }
                ach->done = true;
                ach->all_template_criteria_met = true;
            }
        } else {
            // Complex achievement with criteria: track player with most (or the assigned owner)
            CoopAssignRole role = coop_assignment_role(ach, player_uuid);
            if (role == ASSIGN_SKIP) continue; // assigned to someone else

            cJSON *progress_array = cJSON_GetObjectItem(ach_entry, "progress");
            std::vector<char> player_flags(ach->criteria_count, 0);
            if (cJSON_IsArray(progress_array)) {
                for (int j = 0; j < ach->criteria_count; j++) {
                    cJSON *progress_item;
                    cJSON_ArrayForEach(progress_item, progress_array) {
                        if (cJSON_IsString(progress_item) &&
                            strcmp(progress_item->valuestring, ach->criteria[j]->root_name) == 0) {
                            player_flags[j] = 1;
                            break;
                        }
                    }
                }
            }
            int this_player_count = tracker_count_groups_from_flags(
                ach, player_flags.empty() ? nullptr : player_flags.data());

            if (role == ASSIGN_TAKE || this_player_count > ach->completed_criteria_count) {
                for (int j = 0; j < ach->criteria_count; j++) {
                    ach->criteria[j]->done = player_flags[j];
                }
                ach->completed_criteria_count = tracker_collapse_advancement_groups(ach);
                ach->all_template_criteria_met = (ach->completed_criteria_count >= ach->criteria_progress_total);
                ach->done = game_is_done || ach->all_template_criteria_met;
                if (player_uuid && player_uuid[0] != '\0') {
                    strncpy(ach->first_contributor_uuid, player_uuid,
                            sizeof(ach->first_contributor_uuid) - 1);
                    ach->first_contributor_uuid[sizeof(ach->first_contributor_uuid) - 1] = '\0';
                }
            } else if (game_is_done && !ach->done) {
                ach->done = true;
                ach->all_template_criteria_met = true;
            }
        }
    }
}

/**
 * @brief Merges one player's legacy achievement data into TemplateData (accumulative).
 * Legacy (<=1.6.4): achievements are in stats-change array.
 *
 * `ach_baseline_done` is this player's baseline: achievements they had before
 * the current world. Caller must pre-initialize each ach->done_in_snapshot = true
 * before the first call; we flip to false here for any player missing the ach
 * from their baseline, yielding "done_in_snapshot = true iff ALL players held it".
 */
static void coop_merge_achievements_legacy(TemplateData *td, const cJSON *player_stats_json,
                                           const std::unordered_set<std::string> *ach_baseline_done,
                                           const char *player_uuid) {
    if (!player_stats_json) return;

    cJSON *stats_change = cJSON_GetObjectItem(player_stats_json, "stats-change");
    if (!cJSON_IsArray(stats_change)) return;

    for (int i = 0; i < td->advancement_count; i++) {
        TrackableCategory *ach = td->advancements[i];

        cJSON *stat_entry;
        cJSON_ArrayForEach(stat_entry, stats_change) {
            cJSON *item = stat_entry->child;
            if (item && strcmp(item->string, ach->root_name) == 0 && item->valueint >= 1) {
                // Legacy achievements have no criteria - all are "simple".
                if (!ach->done && player_uuid && player_uuid[0] != '\0' &&
                    ach->first_contributor_uuid[0] == '\0') {
                    strncpy(ach->first_contributor_uuid, player_uuid,
                            sizeof(ach->first_contributor_uuid) - 1);
                    ach->first_contributor_uuid[sizeof(ach->first_contributor_uuid) - 1] = '\0';
                }
                ach->done = true; // OR across players
                break;
            }
        }

        // AND across players: if any player lacks this in their baseline, it's "new".
        if (!ach_baseline_done || ach_baseline_done->find(ach->root_name) == ach_baseline_done->end()) {
            ach->done_in_snapshot = false;
        }
    }
}

/**
 * @brief Merges one player's stat data into TemplateData using modern JSON format (1.13+).
 * Supports HIGHEST (max) or CUMULATIVE (sum) merge modes.
 */
static void coop_merge_stats_modern(TemplateData *td, const cJSON *player_stats_json,
                                    CoopStatMerge merge_mode, MC_Version version,
                                    const char *player_uuid) {
    if (!player_stats_json) return;

    cJSON *stats_obj = cJSON_GetObjectItem(player_stats_json, "stats");
    if (!stats_obj) return;

    // Merge playtime (always use max across players for IGT display)
    cJSON *custom_stats = cJSON_GetObjectItem(stats_obj, "minecraft:custom");
    if (custom_stats) {
        const char *playtime_key = (version >= MC_VERSION_1_17) ? "minecraft:play_time" : "minecraft:play_one_minute";
        cJSON *play_time = cJSON_GetObjectItem(custom_stats, playtime_key);
        if (cJSON_IsNumber(play_time)) {
            long long player_time = (long long) play_time->valuedouble;
            if (player_time > td->play_time_ticks) {
                td->play_time_ticks = player_time;
            }
        }
    }

    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *stat_cat = td->stats[i];

        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];
            if (sub_stat->calc) continue;

            if (sub_stat->stat_category_key[0] != '\0') {
                cJSON *category_obj = cJSON_GetObjectItem(stats_obj, sub_stat->stat_category_key);
                if (category_obj) {
                    cJSON *stat_value = cJSON_GetObjectItem(category_obj, sub_stat->stat_item_key);
                    if (cJSON_IsNumber(stat_value)) {
                        int player_value = stat_value->valueint;
                        if (merge_mode == COOP_STAT_CUMULATIVE) {
                            sub_stat->progress += player_value;
                        } else {
                            // COOP_STAT_HIGHEST: strict-greater so ties keep the
                            // current leader (lowest roster index since we iterate
                            // players in roster order in the caller).
                            if (player_value > sub_stat->progress) {
                                sub_stat->progress = player_value;
                                if (player_uuid && player_uuid[0] != '\0') {
                                    strncpy(sub_stat->highest_contributor_uuid, player_uuid,
                                            sizeof(sub_stat->highest_contributor_uuid) - 1);
                                    sub_stat->highest_contributor_uuid[
                                        sizeof(sub_stat->highest_contributor_uuid) - 1] = '\0';
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

/**
 * @brief Merges one player's stat data into TemplateData using mid-era JSON format (1.7-1.12.2).
 * Flat JSON with stat keys at top level.
 */
static void coop_merge_stats_mid(TemplateData *td, const cJSON *player_stats_json,
                                 CoopStatMerge merge_mode, const char *player_uuid) {
    if (!player_stats_json) return;

    // Merge mid-era playtime
    cJSON *play_time_entry = cJSON_GetObjectItem(player_stats_json, "stat.playOneMinute");
    if (cJSON_IsNumber(play_time_entry)) {
        long long player_time = (long long) play_time_entry->valuedouble;
        if (player_time > td->play_time_ticks) {
            td->play_time_ticks = player_time;
        }
    }

    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *stat_cat = td->stats[i];

        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];
            if (sub_stat->calc) continue;

            cJSON *stat_entry = cJSON_GetObjectItem(player_stats_json, sub_stat->root_name);
            if (cJSON_IsNumber(stat_entry)) {
                int player_value = stat_entry->valueint;
                if (merge_mode == COOP_STAT_CUMULATIVE) {
                    sub_stat->progress += player_value;
                } else {
                    if (player_value > sub_stat->progress) {
                        sub_stat->progress = player_value;
                        if (player_uuid && player_uuid[0] != '\0') {
                            strncpy(sub_stat->highest_contributor_uuid, player_uuid,
                                    sizeof(sub_stat->highest_contributor_uuid) - 1);
                            sub_stat->highest_contributor_uuid[
                                sizeof(sub_stat->highest_contributor_uuid) - 1] = '\0';
                        }
                    }
                }
            }
        }
    }
}

/**
 * @brief Merges one player's stat data using legacy .dat format (<=1.6.4).
 * Legacy stats are in "stats-change" array with numeric IDs.
 *
 * `stat_baselines` is this player's per-stat baseline (from their baseline
 * snapshot). Each raw stat value has the baseline subtracted before merging so
 * each player contributes only session progress.
 */
static void coop_merge_stats_legacy(TemplateData *td, const cJSON *player_stats_json,
                                    CoopStatMerge merge_mode,
                                    const std::unordered_map<std::string, int> *stat_baselines,
                                    const char *player_uuid) {
    if (!player_stats_json) return;

    cJSON *stats_change = cJSON_GetObjectItem(player_stats_json, "stats-change");
    if (!cJSON_IsArray(stats_change)) return;

    // Merge legacy playtime (stat ID 1100), max across players, baseline-subtracted.
    cJSON *stat_entry_iter;
    cJSON_ArrayForEach(stat_entry_iter, stats_change) {
        cJSON *item = stat_entry_iter->child;
        if (item && strcmp(item->string, "1100") == 0) {
            long long baseline_pt = 0;
            if (stat_baselines) {
                auto it = stat_baselines->find("1100");
                if (it != stat_baselines->end()) baseline_pt = it->second;
            }
            long long player_time = (long long) item->valueint - baseline_pt;
            if (player_time < 0) player_time = 0;
            if (player_time > td->play_time_ticks) {
                td->play_time_ticks = player_time;
            }
            break;
        }
    }

    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *stat_cat = td->stats[i];

        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];
            if (sub_stat->calc) continue;

            cJSON *stat_entry;
            cJSON_ArrayForEach(stat_entry, stats_change) {
                cJSON *item_inner = stat_entry->child;
                if (item_inner && strcmp(item_inner->string, sub_stat->root_name) == 0) {
                    int baseline = 0;
                    if (stat_baselines) {
                        auto it = stat_baselines->find(sub_stat->root_name);
                        if (it != stat_baselines->end()) baseline = it->second;
                    }
                    int player_value = item_inner->valueint - baseline;
                    if (player_value < 0) player_value = 0;
                    if (merge_mode == COOP_STAT_CUMULATIVE) {
                        sub_stat->progress += player_value;
                    } else {
                        if (player_value > sub_stat->progress) {
                            sub_stat->progress = player_value;
                            if (player_uuid && player_uuid[0] != '\0') {
                                strncpy(sub_stat->highest_contributor_uuid, player_uuid,
                                        sizeof(sub_stat->highest_contributor_uuid) - 1);
                                sub_stat->highest_contributor_uuid[
                                    sizeof(sub_stat->highest_contributor_uuid) - 1] = '\0';
                            }
                        }
                    }
                    break;
                }
            }
        }
    }
}

/**
 * @brief Merges one player's unlock data into TemplateData using AND semantics.
 * CRAFTMINE (25w14) ONLY — unlocks only exist for that snapshot. An unlock is
 * considered "done" for the group only if every player has obtained it. Caller
 * MUST pre-initialize all unlocks[i]->done = true before the first player is
 * merged (see tracker_update_coop_merged). Each player call flips done to false
 * for any unlock they are missing.
 */
static void coop_merge_unlocks_and(TemplateData *td, const cJSON *player_unlocks_json) {
    if (!td || !player_unlocks_json) return;
    cJSON *obtained = cJSON_GetObjectItem(player_unlocks_json, "obtained");
    for (int i = 0; i < td->unlock_count; i++) {
        TrackableItem *u = td->unlocks[i];
        if (!u || !u->done) continue; // Already flipped false by a prior player.
        cJSON *status = obtained ? cJSON_GetObjectItem(obtained, u->root_name) : nullptr;
        if (!cJSON_IsTrue(status)) u->done = false;
    }
}

// CRAFTMINE ONLY. Per-player view: copy one player's raw unlocks into the template.
static void coop_apply_unlocks_single_player(TemplateData *td, const cJSON *player_unlocks_json) {
    if (!td) return;
    cJSON *obtained = player_unlocks_json ? cJSON_GetObjectItem(player_unlocks_json, "obtained") : nullptr;
    for (int i = 0; i < td->unlock_count; i++) {
        TrackableItem *u = td->unlocks[i];
        if (!u) continue;
        cJSON *status = obtained ? cJSON_GetObjectItem(obtained, u->root_name) : nullptr;
        u->done = cJSON_IsTrue(status);
    }
}

// CRAFTMINE ONLY. Count unlocks after merge for overall-progress math.
static void coop_finalize_unlocks(TemplateData *td) {
    if (!td) return;
    td->unlocks_completed_count = 0;
    for (int i = 0; i < td->unlock_count; i++) {
        if (td->unlocks[i] && td->unlocks[i]->done) td->unlocks_completed_count++;
    }
}

/**
 * @brief Accumulates one player's data into multi-stage goals for co-op merge.
 *
 * For stats, progress is always accumulated (summed) across players — this is NOT
 * affected by the highest/cumulative toggle. For advancements, criteria, and unlocks,
 * completion is OR'd across players. The actual stage progression is evaluated
 * globally in coop_finalize_multi_stage() after all players have been merged.
 */
static void coop_merge_multi_stage(Tracker *t, const char *uuid, TemplateData *td,
                                   const cJSON *player_adv_json,
                                   const cJSON *player_stats_json, const cJSON *player_unlocks_json,
                                   MC_Version version) {
    if (td->multi_stage_goal_count == 0) return;
    if (!player_adv_json && !player_stats_json) return;

    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        MultiStageGoal *goal = td->multi_stage_goals[i];

        for (int j = 0; j < goal->stage_count; j++) {
            SubGoal *stage = goal->stages[j];

            if (stage->type == SUBGOAL_MANUAL) continue;

            switch (stage->type) {
                case SUBGOAL_ADVANCEMENT:
                    if (player_adv_json) {
                        cJSON *adv_entry = cJSON_GetObjectItem(player_adv_json, stage->root_name);
                        if (adv_entry && cJSON_IsTrue(cJSON_GetObjectItem(adv_entry, "done"))) {
                            stage->coop_completed = true;
                        }
                    }
                    break;

                case SUBGOAL_STAT: {
                    int player_progress = 0;
                    if (version <= MC_VERSION_1_6_4) {
                        // Legacy: look up from already-merged stats in TemplateData
                        for (int c_idx = 0; c_idx < td->stat_count; c_idx++) {
                            for (int s_idx = 0; s_idx < td->stats[c_idx]->criteria_count; s_idx++) {
                                TrackableItem *sub = td->stats[c_idx]->criteria[s_idx];
                                if (strcmp(sub->root_name, stage->root_name) == 0) {
                                    player_progress = sub->progress;
                                    goto stat_found_coop;
                                }
                            }
                        }
                    stat_found_coop:;
                    } else if (version <= MC_VERSION_1_12_2) {
                        cJSON *stat_entry = cJSON_GetObjectItem(player_stats_json, stage->root_name);
                        if (cJSON_IsNumber(stat_entry)) {
                            player_progress = stat_entry->valueint;
                        }
                    } else {
                        cJSON *stats_obj = cJSON_GetObjectItem(player_stats_json, "stats");
                        if (stats_obj) {
                            char root_copy[192];
                            strncpy(root_copy, stage->root_name, sizeof(root_copy) - 1);
                            root_copy[sizeof(root_copy) - 1] = '\0';
                            char *item_key = strchr(root_copy, '/');
                            if (item_key) {
                                *item_key = '\0';
                                item_key++;
                                cJSON *cat_obj = cJSON_GetObjectItem(stats_obj, root_copy);
                                if (cat_obj) {
                                    cJSON *val = cJSON_GetObjectItem(cat_obj, item_key);
                                    if (cJSON_IsNumber(val)) {
                                        player_progress = val->valueint;
                                    }
                                }
                            }
                        }
                    }

                    // Stats in multi-stage goals are ALWAYS cumulative (summed across players).
                    // A stage counting from when it was reached instead replaces this sum with the
                    // per-player counts in coop_apply_stat_stage_baselines, which needs each player's
                    // own value, so it is recorded here while we still have it on its own.
                    coop_record_stat_stage_raw(t, uuid, goal, stage, player_progress);
                    stage->current_stat_progress += player_progress;
                    break;
                }

                case SUBGOAL_CRITERION:
                    if (version >= MC_VERSION_1_12) {
                        if (player_adv_json) {
                            cJSON *adv_entry = cJSON_GetObjectItem(player_adv_json, stage->parent_advancement);
                            if (adv_entry) {
                                cJSON *criteria_obj = cJSON_GetObjectItem(adv_entry, "criteria");
                                if (criteria_obj && cJSON_HasObjectItem(criteria_obj, stage->root_name)) {
                                    stage->coop_completed = true;
                                }
                            }
                        }
                    } else if (version >= MC_VERSION_1_7_2) {
                        if (player_stats_json) {
                            cJSON *ach_entry = cJSON_GetObjectItem(player_stats_json, stage->parent_advancement);
                            if (ach_entry) {
                                cJSON *progress_array = cJSON_GetObjectItem(ach_entry, "progress");
                                if (cJSON_IsArray(progress_array)) {
                                    cJSON *p_item;
                                    cJSON_ArrayForEach(p_item, progress_array) {
                                        if (cJSON_IsString(p_item) &&
                                            strcmp(p_item->valuestring, stage->root_name) == 0) {
                                            stage->coop_completed = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    break;

                case SUBGOAL_UNLOCK:
                    if (player_unlocks_json) {
                        cJSON *obtained_obj = cJSON_GetObjectItem(player_unlocks_json, "obtained");
                        if (obtained_obj && cJSON_IsTrue(cJSON_GetObjectItem(obtained_obj, stage->root_name))) {
                            stage->coop_completed = true;
                        }
                    }
                    break;

                case SUBGOAL_MANUAL:
                default:
                    break;
            }
        }
    }
}

static bool coop_finalize_multi_stage(Tracker *t) {
    TemplateData *td = t->template_data;
    bool any_changed = false;
    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        MultiStageGoal *goal = td->multi_stage_goals[i];
        int previous_stage = goal->current_stage;
        std::vector<bool> base_satisfied(goal->stage_count, false);

        // Stages counting from when they were reached hold a raw sum until now; turn it into the
        // per-player counts before anything is judged complete. The stage the goal stood on is the
        // one being worked on, so a player contributing to it without a zero point gets one here.
        coop_apply_stat_stage_baselines(t, goal, goal->current_stage);

        for (int j = 0; j < goal->stage_count; j++) {
            SubGoal *stage = goal->stages[j];

            if (stage->type == SUBGOAL_MANUAL) break;

            bool stage_completed = false;
            if (stage->type == SUBGOAL_STAT) {
                // A required_progress of -1 is an infinite counter that never completes on its own.
                stage_completed = (stage->required_progress > 0 &&
                                   ms_stat_stage_counts(stage) &&
                                   stage->current_stat_progress >= stage->required_progress);
            } else {
                stage_completed = stage->coop_completed;
            }

            // Store the game-trigger result so recalculation paths can re-derive current_stage and regress.
            stage->game_trigger_met = stage_completed;

            // Base satisfaction: own trigger OR linked goals. The "complete with next stage" rule is
            // applied afterwards by ms_compute_current_stage. Chains of linked goals resolve through
            // the fixed-point iteration in the caller.
            base_satisfied[j] = stage_completed ||
                                (stage->linked_goal_count > 0 &&
                                 check_linked_goals_satisfied(td, stage->linked_goals,
                                                              stage->linked_goal_count,
                                                              stage->linked_goal_mode));
        }

        goal->current_stage = ms_compute_current_stage(goal, base_satisfied);
        if (goal->current_stage != previous_stage) {
            any_changed = true;
            // The stage the lobby just moved onto starts everyone at 0 from here.
            coop_apply_stat_stage_baselines(t, goal, goal->current_stage);
        }
    }

    return any_changed;
}

/**
 * @brief After merging all players' stat data, finalize stat completion status.
 * Applies manual overrides and determines done flags based on merged progress values.
 */
// Look up a stat override key ("root" or "root.criteria.sub") across one or many
// per-UUID subtrees. When uuid is null/empty, returns true if ANY UUID subtree has
// the key set true. Falls back to legacy-flat schema when no UUID subtrees exist.
static bool stat_override_is_true(cJSON *section_obj, const char *uuid, const char *key) {
    if (!section_obj || !cJSON_IsObject(section_obj) || !key) return false;

    if (uuid && uuid[0] != '\0') {
        cJSON *sub = cJSON_GetObjectItem(section_obj, uuid);
        if (cJSON_IsObject(sub)) {
            cJSON *v = cJSON_GetObjectItem(sub, key);
            return cJSON_IsBool(v) && cJSON_IsTrue(v);
        }
        // Legacy-flat fallback.
        for (cJSON *c = section_obj->child; c; c = c->next) {
            if (!cJSON_IsObject(c)) {
                cJSON *v = cJSON_GetObjectItem(section_obj, key);
                return cJSON_IsBool(v) && cJSON_IsTrue(v);
            }
        }
        return false;
    }

    // Merge mode: OR across all UUID subtrees.
    bool had_subtree = false;
    for (cJSON *child = section_obj->child; child; child = child->next) {
        if (cJSON_IsObject(child)) {
            had_subtree = true;
            cJSON *v = cJSON_GetObjectItem(child, key);
            if (cJSON_IsBool(v) && cJSON_IsTrue(v)) return true;
        }
    }
    if (!had_subtree) {
        cJSON *v = cJSON_GetObjectItem(section_obj, key);
        return cJSON_IsBool(v) && cJSON_IsTrue(v);
    }
    return false;
}

// Identify the sole UUID subtree under `section_obj` whose `key` is set to true.
// uuid_filter: when non-null, only that subtree is consulted (HOST_ONLY mode); the
// returned UUID is the filter itself if it has the key set, else empty.
// uuid_filter null: ANY_PLAYER mode; returns the lone completer's UUID or empty if
// zero or more-than-one player has the key set (multi-manual = no face).
static void compute_stat_manual_completer(cJSON *section_obj,
                                          const char *uuid_filter,
                                          const char *key,
                                          char *out, size_t out_size) {
    if (out_size == 0) return;
    out[0] = '\0';
    if (!section_obj || !cJSON_IsObject(section_obj) || !key) return;

    if (uuid_filter && uuid_filter[0] != '\0') {
        cJSON *sub = cJSON_GetObjectItem(section_obj, uuid_filter);
        if (cJSON_IsObject(sub)) {
            cJSON *v = cJSON_GetObjectItem(sub, key);
            if (cJSON_IsBool(v) && cJSON_IsTrue(v)) {
                strncpy(out, uuid_filter, out_size - 1);
                out[out_size - 1] = '\0';
            }
        }
        return;
    }

    int hits = 0;
    const char *match = nullptr;
    for (cJSON *child = section_obj->child; child; child = child->next) {
        if (!cJSON_IsObject(child)) continue;
        cJSON *v = cJSON_GetObjectItem(child, key);
        if (cJSON_IsBool(v) && cJSON_IsTrue(v)) {
            hits++;
            if (hits == 1) match = child->string;
            if (hits > 1) return; // multi-manual: leave out empty
        }
    }
    if (hits == 1 && match) {
        strncpy(out, match, out_size - 1);
        out[out_size - 1] = '\0';
    }
}

static void coop_finalize_stats(TemplateData *td, cJSON *settings_json, const char *uuid) {
    cJSON *section_obj = settings_json ? cJSON_GetObjectItem(settings_json, "stat_progress_override") : nullptr;

    td->stats_completed_count = 0;
    td->stats_completed_criteria_count = 0;

    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *stat_cat = td->stats[i];
        stat_cat->completed_criteria_count = 0;

        bool parent_forced_true = stat_override_is_true(section_obj, uuid, stat_cat->root_name);
        stat_cat->is_manually_completed = parent_forced_true;
        compute_stat_manual_completer(section_obj, uuid, stat_cat->root_name,
                                      stat_cat->manual_completer_uuid,
                                      sizeof(stat_cat->manual_completer_uuid));

        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub_stat = stat_cat->criteria[j];
            bool naturally_done = (sub_stat->goal > 0 && sub_stat->progress >= sub_stat->goal);

            bool sub_forced_true;
            if (stat_cat->criteria_count == 1) {
                sub_forced_true = parent_forced_true;
                // Single-stat category shares the parent override key, so the
                // sub-stat's manual completer is the parent's by definition.
                memcpy(sub_stat->manual_completer_uuid, stat_cat->manual_completer_uuid,
                       sizeof(sub_stat->manual_completer_uuid));
            } else {
                char sub_stat_key[512];
                snprintf(sub_stat_key, sizeof(sub_stat_key), "%s.criteria.%s",
                         stat_cat->root_name, sub_stat->root_name);
                sub_forced_true = stat_override_is_true(section_obj, uuid, sub_stat_key);
                compute_stat_manual_completer(section_obj, uuid, sub_stat_key,
                                              sub_stat->manual_completer_uuid,
                                              sizeof(sub_stat->manual_completer_uuid));
            }
            sub_stat->is_manually_completed = sub_forced_true;

            sub_stat->done = naturally_done || sub_forced_true || parent_forced_true;
            if (sub_stat->done) stat_cat->completed_criteria_count++;
        }

        bool all_children_done = (stat_cat->criteria_count > 0 &&
                                  stat_cat->completed_criteria_count >= stat_cat->criteria_count);
        stat_cat->done = all_children_done || parent_forced_true;

        if (stat_cat->done) td->stats_completed_count++;
        td->stats_completed_criteria_count += stat_cat->completed_criteria_count;
    }
}

/**
 * @brief After merging all players' advancement data, finalize advancement completion counts.
 */
static void coop_finalize_advancements(TemplateData *td) {
    td->advancements_completed_count = 0;
    td->completed_criteria_count = 0;

    for (int i = 0; i < td->advancement_count; i++) {
        TrackableCategory *adv = td->advancements[i];
        if (adv->done && !adv->is_recipe) td->advancements_completed_count++;
        td->completed_criteria_count += adv->completed_criteria_count;
    }
}

// "No world" has two spellings: tracker_reinit_paths() clears world_name to "" when no saves path
// could be resolved, while find_player_data_files() writes the "No Worlds Found" placeholder when
// the saves path holds no world. Both mean the same thing, so a plain strcmp between them reported
// a world change on every update.
static bool world_names_match(const char *a, const char *b) {
    const bool a_none = (a[0] == '\0' || strcmp(a, "No Worlds Found") == 0);
    const bool b_none = (b[0] == '\0' || strcmp(b, "No Worlds Found") == 0);
    if (a_none || b_none) return a_none && b_none;
    return strcmp(a, b) == 0;
}

// Reads the stored zero points into the per-player store. Every player's subtree is read, not just
// the local one, because a co-op stage sums the counts of everyone contributing to it. An entry only
// applies if it belongs to this world and to the stat the stage still tracks; anything else is left
// on file untouched, which is what lets leaving a world and coming back resume where it left off.
// A zero point already held in memory wins, so the running state is never overwritten by the file.
static void tracker_load_stat_stage_baselines(Tracker *t, cJSON *settings_json) {
    auto *map = stat_stage_baseline_map(t);
    if (!t || !map || !t->template_data || !settings_json) return;

    cJSON *section = cJSON_GetObjectItem(settings_json, "stat_stage_baselines");
    if (!cJSON_IsObject(section)) return;

    for (int i = 0; i < t->template_data->multi_stage_goal_count; i++) {
        MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
        if (!goal) continue;
        for (int j = 0; j < goal->stage_count; j++) {
            SubGoal *stage = goal->stages[j];
            if (!stage || !stage->count_from_stage) continue;

            const std::string file_key = stat_stage_file_key(goal, stage);
            for (cJSON *player = section->child; player; player = player->next) {
                if (!cJSON_IsObject(player) || !player->string) continue;

                cJSON *entry = cJSON_GetObjectItem(player, file_key.c_str());
                if (!cJSON_IsObject(entry)) continue;

                cJSON *world = cJSON_GetObjectItem(entry, "world");
                cJSON *stat = cJSON_GetObjectItem(entry, "stat");
                cJSON *value = cJSON_GetObjectItem(entry, "value");
                if (!cJSON_IsString(world) || !cJSON_IsString(stat) || !cJSON_IsNumber(value)) continue;
                if (!world_names_match(t->world_name, world->valuestring)) continue;
                if (strcmp(stat->valuestring, stage->root_name) != 0) continue;

                std::string key = player->string;
                key += '|';
                key += file_key;

                StatStageBaseline &e = (*map)[key];
                if (e.baseline_set) continue; // memory wins over the file

                e.baseline = value->valueint;
                e.baseline_set = true;
                e.forget = false;
                e.world = world->valuestring;
                e.stat = stat->valuestring;
            }
        }
    }
}

// Writes the store back to settings.json. Called whenever a zero point is taken or dropped, from the
// full update and from the Hermes poll alike, because the gap between the two can be a whole autosave.
// Keys the store knows nothing about are left exactly as they are: those belong to other worlds and
// other templates, and deleting them is what would lose a world on the way back to it.
static void tracker_flush_stat_stage_baselines(Tracker *t) {
    auto *map = stat_stage_baseline_map(t);
    if (!t || !map) return;
    t->stat_stage_baselines_dirty = false;

    cJSON *root = cJSON_from_file(get_settings_file_path());
    if (!root) return;

    cJSON *section = cJSON_GetObjectItem(root, "stat_stage_baselines");
    if (!cJSON_IsObject(section)) {
        cJSON_DeleteItemFromObject(root, "stat_stage_baselines");
        section = cJSON_AddObjectToObject(root, "stat_stage_baselines");
    }
    if (!section) {
        cJSON_Delete(root);
        return;
    }

    for (auto it = map->begin(); it != map->end();) {
        size_t bar = it->first.find('|');
        if (bar == std::string::npos || bar == 0) {
            ++it;
            continue;
        }
        const std::string uuid = it->first.substr(0, bar);
        const std::string file_key = it->first.substr(bar + 1);

        cJSON *sub = settings_get_player_progress_subobj(section, uuid.c_str(), nullptr);
        if (!sub) {
            ++it;
            continue;
        }

        if (it->second.baseline_set) {
            cJSON_DeleteItemFromObject(sub, file_key.c_str());
            cJSON *entry = cJSON_CreateObject();
            cJSON_AddStringToObject(entry, "world", it->second.world.c_str());
            cJSON_AddStringToObject(entry, "stat", it->second.stat.c_str());
            cJSON_AddNumberToObject(entry, "value", it->second.baseline);
            cJSON_AddItemToObject(sub, file_key.c_str(), entry);
            ++it;
        } else if (it->second.forget) {
            // Void rather than merely out of scope: off the file and out of the store, so the stage
            // takes a fresh zero point the next time it is reached.
            cJSON_DeleteItemFromObject(sub, file_key.c_str());
            it = map->erase(it);
        } else {
            ++it;
        }
    }

    SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
    cJSON_write_to_file_atomic(get_settings_file_path(), root);
    cJSON_Delete(root);
}

// Periodically recheck file changes
void tracker_update(Tracker *t, const AppSettings *settings) {
    // Detect if the world has changed since the last update.
    const bool world_changed = !world_names_match(t->world_name, t->template_data->last_known_world_name);
    if (world_changed) {
        // Save notes for the OLD world before doing anything else
        tracker_save_notes(t, settings);

        // Reset custom progress and manual stat overrides on world change
        tracker_reset_progress_on_world_change(t, settings);

        // Update the notes path to the new world and reload the notes content
        tracker_update_notes_path(t, settings);

        // Load from new file into buffer
        tracker_load_notes(t, settings);

        // Invalidate the old UI widget state by changing its future ID
        t->notes_widget_id_counter++;
    }
    // After the check, update the last known world name to the current one for the next cycle.
    strncpy(t->template_data->last_known_world_name, t->world_name,
            sizeof(t->template_data->last_known_world_name) - 1);
    t->template_data->last_known_world_name[sizeof(t->template_data->last_known_world_name) - 1] = '\0';


    MC_Version version = settings_get_version_from_string(settings->version_str);

    // Capture the last-write time of the advancement/achievement source file so the Hermes
    // replay can treat the game files as authoritative (see tracker_hermes_replay_window).
    // 1.12+ stores advancements in their own file; earlier eras keep achievements in the stats file.
    {
        const char *adv_src = (version >= MC_VERSION_1_12) ? t->advancements_path : t->stats_path;
        t->hermes_adv_file_mtime_ms = get_file_mtime_ms(adv_src);
    }

    // Legacy Snapshot Logic
    // ONLY USING SNAPSHOTTING LOGIC IF *NOT* USING StatsPerWorld MOD
    // If StatsPerWorld is enabled, we read directly from per-world stat files (no baseline needed).
    // Otherwise, each player has their own baseline captured/loaded on world change.
    const PlayerLegacySnapshot *legacy_baseline = nullptr;
    if (version <= MC_VERSION_1_6_4 && !settings->using_stats_per_world_legacy) {
        if (!world_names_match(t->world_name, t->template_data->snapshot_world_name)) {
            log_message(LOG_INFO, "[TRACKER] Legacy world change detected. Invalidating baselines for world: %s\n",
                        t->world_name);
            tracker_clear_legacy_player_snapshots(t);
            strncpy(t->template_data->snapshot_world_name, t->world_name, MAX_PATH_LENGTH - 1);
            t->template_data->snapshot_world_name[MAX_PATH_LENGTH - 1] = '\0';
            t->template_data->playtime_snapshot = 0;
        }
        legacy_baseline = tracker_ensure_player_legacy_baseline(
            t, settings, settings->local_player.username, t->stats_path, t->world_name);
        if (legacy_baseline) {
            t->template_data->playtime_snapshot = legacy_baseline->playtime_snapshot;
        }
    }

    // Hermes runs ahead of the game files, and a save (e.g. on pause) touches the whole world folder,
    // so dmon can fire this rebuild while stats.json still holds the previous save's numbers. Reading
    // those back drops a stat, and the value coming back afterwards reads as fresh progress to the
    // compact stack, which pops the line a second time. Stats only count up inside a world, so a disk
    // value below the one we hold is stale: keep the higher. Off on a world change, where lower is real.
    const bool hermes_stat_floor = settings_hermes_enabled(settings) && t->hermes_active && !world_changed;
    // A Calculated Stat can go down, so its floor is kept per ingredient (raw game stats) instead.
    std::vector<int> stat_floor;
    std::vector<double> calc_floor;
    if (hermes_stat_floor) {
        for (int i = 0; i < t->template_data->stat_count; i++) {
            const TrackableCategory *stat_cat = t->template_data->stats[i];
            if (!stat_cat) continue;
            for (int j = 0; j < stat_cat->criteria_count; j++) {
                const TrackableItem *sub_stat = stat_cat->criteria[j];
                stat_floor.push_back(sub_stat ? sub_stat->progress : 0);
                if (sub_stat && sub_stat->calc) {
                    for (int k = 0; k < sub_stat->calc->ingredient_count; k++)
                        calc_floor.push_back(sub_stat->calc->ingredients[k].value);
                }
            }
        }
    }

    // Load all necessary player files ONCE
    cJSON *player_adv_json = nullptr;
    // (strlen(t->advancements_path) > 0) ? cJSON_from_file(t->advancements_path) : nullptr;
    cJSON *player_stats_json = (strlen(t->stats_path) > 0) ? cJSON_from_file(t->stats_path) : nullptr;
    cJSON *player_unlocks_json = (strlen(t->unlocks_path) > 0) ? cJSON_from_file(t->unlocks_path) : nullptr;
    cJSON *settings_json = cJSON_from_file(get_settings_file_path());

    // Version-based Dispatch
    const char *self_uuid = settings->local_player.uuid;
    if (version <= MC_VERSION_1_6_4) {
        // If StatsPerWorld mod is enabled, stats file is per-world, still using IDs
        tracker_update_stats_legacy(t, player_stats_json, self_uuid, legacy_baseline);
    } else if (version >= MC_VERSION_1_7_2 && version <= MC_VERSION_1_11_2) {
        // Mid-Era: 1.7.2 through 1.11.2
        // This function handles both achievements and stats for this range.
        tracker_update_achievements_and_stats_mid(t, player_stats_json, self_uuid);
    } else if (version >= MC_VERSION_1_12 && version <= MC_VERSION_1_12_2) {
        // Hybrid Era: 1.12.x (Modern Advancements, Mid-era Stats)
        player_adv_json = (strlen(t->advancements_path) > 0) ? cJSON_from_file(t->advancements_path) : nullptr;
        tracker_update_advancements_modern(t, player_adv_json);
        tracker_update_stats_mid(t, player_stats_json, settings_json, self_uuid); // Use the new stats-only function
    } else if (version >= MC_VERSION_1_13) {
        // Modern Era: 1.13+
        player_adv_json = (strlen(t->advancements_path) > 0) ? cJSON_from_file(t->advancements_path) : nullptr;
        tracker_update_advancements_modern(t, player_adv_json);

        // Needs version for playtime as 1.17 renames minecraft:play_one_minute into minecraft:play_time
        tracker_update_stats_modern(t, player_stats_json, settings_json, version, self_uuid);
        tracker_update_unlock_progress(t, player_unlocks_json); // Just returns if unlocks don't exist
    }

    // No stats file (no world open): the loaders above bailed before reading the manual overrides,
    // so re-apply them here or a template reload (e.g. Apply Settings) drops every ticked stat.
    if (!player_stats_json) {
        tracker_apply_stat_overrides_without_file(t, settings_json, self_uuid);
    }

    // Re-apply the Hermes floor over whatever the (possibly not-yet-rewritten) stats file just set.
    // Only the raw value and its own done flag are restored here; the category counters and the
    // template totals are recomputed by tracker_update_stat_linked_goals in the loop below.
    if (hermes_stat_floor) {
        size_t fi = 0;
        size_t ci = 0;
        for (int i = 0; i < t->template_data->stat_count; i++) {
            TrackableCategory *stat_cat = t->template_data->stats[i];
            if (!stat_cat) continue;
            for (int j = 0; j < stat_cat->criteria_count && fi < stat_floor.size(); j++, fi++) {
                TrackableItem *sub_stat = stat_cat->criteria[j];
                if (sub_stat && sub_stat->calc) {
                    CalcStat *calc = sub_stat->calc;
                    for (int k = 0; k < calc->ingredient_count && ci < calc_floor.size(); k++, ci++) {
                        if (calc->ingredients[k].value < calc_floor[ci]) calc->ingredients[k].value = calc_floor[ci];
                    }
                    sub_stat->progress = calc_stat_progress(calc);
                    if (!sub_stat->is_manually_completed && sub_stat->goal > 0)
                        sub_stat->done = (sub_stat->progress >= sub_stat->goal);
                    continue;
                }
                if (!sub_stat || sub_stat->progress >= stat_floor[fi]) continue;
                sub_stat->progress = stat_floor[fi];
                if (!sub_stat->is_manually_completed && sub_stat->goal > 0)
                    sub_stat->done = (sub_stat->progress >= sub_stat->goal);
            }
        }
    }

    // Pass the parsed data to the update functions
    tracker_update_custom_progress(t, settings_json, settings, settings->local_player.uuid);
    tracker_load_stat_stage_baselines(t, settings_json);
    tracker_update_multi_stage_progress(t, player_adv_json, player_stats_json, player_unlocks_json, version, settings,
                                        hermes_stat_floor);
    // Fixed-point iteration: run until no new completions occur (handles arbitrary-depth chains).
    // Counters participate so that stats/custom goals/counters can all link to counters.
    // Safety cap of 32 iterations prevents infinite loops from unexpected circular references.
    {
        bool changed;
        int guard = 0;
        do {
            changed = tracker_update_custom_goal_linked_goals(t);
            changed |= tracker_update_stat_linked_goals(t);
            changed |= tracker_update_counter_goals(t);
            changed |= tracker_update_multi_stage_progress(t, player_adv_json, player_stats_json,
                                                           player_unlocks_json, version, settings,
                                                           hermes_stat_floor);
        } while (changed && ++guard < 32);
    }
    tracker_calculate_overall_progress(t, version, settings); //THIS TRACKS SUB-ADVANCEMENTS AND EVERYTHING ELSE
    tracker_refresh_igt(t, settings);

    // A stage that just started counting (or stopped) has to reach the file now: the whole point of
    // the baseline is that it survives a restart. Stage entry is rare, so this write is too.
    if (t->stat_stage_baselines_dirty) {
        tracker_flush_stat_stage_baselines(t);
    }

    // Clean up the parsed JSON objects
    cJSON_Delete(player_adv_json);
    cJSON_Delete(player_stats_json);
    cJSON_Delete(player_unlocks_json);
    cJSON_Delete(settings_json);
}

// Merge one player's on-disk save files (by UUID) into the group template.
// Shared by the live-roster loop and the ghost loop in tracker_update_coop_merged.
// The merge functions key on `uuid` for contributor stamping, so ghosts flow
// through the same pipeline as connected players. `username` is only used for
// legacy (<= 1.6.4) .dat filenames; ghosts are never legacy (discovery skips it).
// single_player_unlocks: false for the All-Players AND-merge (caller pre-inits all
// unlocks to true, each player ANDs theirs in); true for an individual-player view
// (craftmine), where the unlocks are applied as that one player's state directly.
static void coop_merge_one_player_from_disk(Tracker *t, const AppSettings *settings,
                                            MC_Version version, const char *uuid,
                                            const char *username,
                                            std::unordered_map<std::string, int> *hermes_cache,
                                            bool single_player_unlocks) {
    // Find this player's data files by UUID
    char player_adv_path[MAX_PATH_LENGTH];
    char player_stats_path[MAX_PATH_LENGTH];
    char player_unlocks_path[MAX_PATH_LENGTH];

    find_player_data_files_for_uuid(
        t->saves_path, version, settings->using_stats_per_world_legacy,
        t->world_name, uuid, username,
        player_adv_path, player_stats_path, player_unlocks_path, MAX_PATH_LENGTH
    );

    // Record this player's advancement/achievement file mtime (unix ms) so the Hermes replay
    // can leave already-persisted advancement state to the game files (disk authority). 1.12+
    // keeps advancements in their own file; earlier eras store achievements in the stats file.
    if (uuid && uuid[0] != '\0') {
        if (auto *adv_mtimes = static_cast<std::unordered_map<std::string, uint64_t> *>(t->hermes_adv_mtime_by_uuid)) {
            const char *adv_src = (version >= MC_VERSION_1_12) ? player_adv_path : player_stats_path;
            std::string key(uuid);
            for (char &c: key) c = (char) tolower((unsigned char) c);
            (*adv_mtimes)[key] = get_file_mtime_ms(adv_src);
        }
    }

    // Parse the player's JSON files
    cJSON *player_adv_json = (player_adv_path[0] != '\0') ? cJSON_from_file(player_adv_path) : nullptr;
    cJSON *player_stats_json = (player_stats_path[0] != '\0') ? cJSON_from_file(player_stats_path) : nullptr;
    cJSON *player_unlocks_json = (player_unlocks_path[0] != '\0') ? cJSON_from_file(player_unlocks_path) : nullptr;

    // LEGACY (<=1.6.4) ONLY: for non-host players, override the stats JSON with
    // whatever the receiver uploaded over the wire. Legacy stats live outside
    // the world folder (per-launcher), so the on-disk file here belongs to the
    // host and can't represent any receiver's progress.
    void *uploaded_bytes = nullptr;
    if (version <= MC_VERSION_1_6_4 && g_coop_ctx &&
        strcmp(uuid, settings->local_player.uuid) != 0) {
        uint32_t uploaded_size = 0;
        if (coop_net_get_legacy_stats_upload(g_coop_ctx, uuid,
                                             &uploaded_bytes, &uploaded_size,
                                             nullptr, 0)) {
            cJSON *parsed = cJSON_ParseWithLength((const char *) uploaded_bytes,
                                                  (size_t) uploaded_size);
            if (parsed) {
                cJSON_Delete(player_stats_json);
                player_stats_json = parsed;
            }
        }
    }

    // Merge advancements/achievements
    if (version <= MC_VERSION_1_6_4) {
        coop_merge_achievements_legacy(t->template_data, player_stats_json, nullptr, uuid);
        coop_merge_stats_legacy(t->template_data, player_stats_json, settings->coop_stat_merge, nullptr, uuid);
    } else if (version >= MC_VERSION_1_7_2 && version <= MC_VERSION_1_11_2) {
        coop_merge_achievements_mid(t->template_data, player_stats_json, uuid);
        coop_merge_stats_mid(t->template_data, player_stats_json, settings->coop_stat_merge, uuid);
    } else if (version >= MC_VERSION_1_12 && version <= MC_VERSION_1_12_2) {
        coop_merge_advancements_modern(t->template_data, player_adv_json, uuid);
        coop_merge_stats_mid(t->template_data, player_stats_json, settings->coop_stat_merge, uuid);
    } else if (version >= MC_VERSION_1_13) {
        coop_merge_advancements_modern(t->template_data, player_adv_json, uuid);
        coop_merge_stats_modern(t->template_data, player_stats_json, settings->coop_stat_merge, version, uuid);
    }
    coop_store_calc_values(t, uuid, player_stats_json, version);
    coop_merge_calc_stats(t, uuid, settings->coop_stat_merge);

    // CRAFTMINE ONLY: combined view AND-merges into the group result; an
    // individual-player view applies this player's unlocks as-is.
    if (version == MC_VERSION_25W14CRAFTMINE) {
        if (single_player_unlocks) {
            coop_apply_unlocks_single_player(t->template_data, player_unlocks_json);
        } else {
            coop_merge_unlocks_and(t->template_data, player_unlocks_json);
        }
    }

    // Merge multi-stage goals (global — any player any stage)
    coop_merge_multi_stage(t, uuid, t->template_data, player_adv_json, player_stats_json,
                           player_unlocks_json, version);

    // Seed the Hermes per-player stat cache with this player's current values.
    // This prevents double-counting when the first Hermes event arrives after
    // a file-based merge — without seeding, old_value would be 0 and the entire
    // file-based value would be added as a delta on top of the merged total.
    if (hermes_cache && settings_hermes_enabled(settings) &&
        settings->coop_stat_merge == COOP_STAT_CUMULATIVE &&
        player_stats_json && uuid[0] != '\0') {
        std::string uuid_prefix = uuid;
        uuid_prefix += ':';

        if (version >= MC_VERSION_1_13) {
            // Modern: stats → { "minecraft:custom": { "minecraft:play_time": 123, ... }, ... }
            cJSON *stats_obj = cJSON_GetObjectItem(player_stats_json, "stats");
            if (stats_obj) {
                for (int i = 0; i < t->template_data->stat_count; i++) {
                    TrackableCategory *sc = t->template_data->stats[i];
                    for (int j = 0; j < sc->criteria_count; j++) {
                        TrackableItem *sub = sc->criteria[j];
                        if (sub->stat_category_key[0] == '\0') continue;
                        cJSON *cat_obj = cJSON_GetObjectItem(stats_obj, sub->stat_category_key);
                        if (!cat_obj) continue;
                        cJSON *val = cJSON_GetObjectItem(cat_obj, sub->stat_item_key);
                        if (cJSON_IsNumber(val)) {
                            // Build the Hermes-format key: "minecraft.picked_up:minecraft.oak_log"
                            // Hermes uses dots where the JSON has colons in the category/item prefix
                            char hermes_key[384];
                            char h_cat[192], h_item[192];
                            strncpy(h_cat, sub->stat_category_key, sizeof(h_cat) - 1);
                            h_cat[sizeof(h_cat) - 1] = '\0';
                            strncpy(h_item, sub->stat_item_key, sizeof(h_item) - 1);
                            h_item[sizeof(h_item) - 1] = '\0';
                            // Convert "minecraft:picked_up" → "minecraft.picked_up"
                            char *colon_pos = strchr(h_cat, ':');
                            if (colon_pos) *colon_pos = '.';
                            colon_pos = strchr(h_item, ':');
                            if (colon_pos) *colon_pos = '.';
                            snprintf(hermes_key, sizeof(hermes_key), "%s:%s", h_cat, h_item);
                            (*hermes_cache)[uuid_prefix + hermes_key] = val->valueint;
                        }
                    }
                }
            }
        } else {
            // Legacy/mid-era: flat JSON with stat keys at top level
            for (int i = 0; i < t->template_data->stat_count; i++) {
                TrackableCategory *sc = t->template_data->stats[i];
                for (int j = 0; j < sc->criteria_count; j++) {
                    TrackableItem *sub = sc->criteria[j];
                    cJSON *val = cJSON_GetObjectItem(player_stats_json, sub->root_name);
                    if (cJSON_IsNumber(val)) {
                        (*hermes_cache)[uuid_prefix + sub->root_name] = val->valueint;
                    }
                }
            }
        }

        // SUBGOAL_STAT stages in multi-stage goals share the same delta cache but
        // are never covered by the regular stat-category seed above. Without a
        // baseline the first live Hermes event treats the player's entire disk
        // total as a delta and double-counts it into the stage (self-heals only on
        // the next game save). Seed each stat stage's per-player disk value here,
        // keyed exactly like the live-event path in hermes_apply_stat_event_cumulative.
        for (int i = 0; i < t->template_data->multi_stage_goal_count; i++) {
            MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
            if (!goal) continue;
            for (int j = 0; j < goal->stage_count; j++) {
                SubGoal *stage = goal->stages[j];
                if (!stage || stage->type != SUBGOAL_STAT) continue;

                int player_value = 0;
                std::string stat_key;

                if (version >= MC_VERSION_1_13) {
                    // Modern stage root_name: "minecraft:picked_up/minecraft:oak_log"
                    const char *slash = strchr(stage->root_name, '/');
                    if (!slash) continue;
                    size_t cat_len = (size_t) (slash - stage->root_name);
                    char cat_json[192], item_json[192];
                    if (cat_len == 0 || cat_len >= sizeof(cat_json)) continue;
                    strncpy(cat_json, stage->root_name, cat_len);
                    cat_json[cat_len] = '\0';
                    strncpy(item_json, slash + 1, sizeof(item_json) - 1);
                    item_json[sizeof(item_json) - 1] = '\0';

                    cJSON *stats_obj = cJSON_GetObjectItem(player_stats_json, "stats");
                    if (!stats_obj) continue;
                    cJSON *cat_obj = cJSON_GetObjectItem(stats_obj, cat_json);
                    if (!cat_obj) continue;
                    cJSON *val = cJSON_GetObjectItem(cat_obj, item_json);
                    if (!cJSON_IsNumber(val)) continue;
                    player_value = val->valueint;

                    // Rebuild the Hermes-format key: colons in cat/item become dots.
                    char *colon_pos = strchr(cat_json, ':');
                    if (colon_pos) *colon_pos = '.';
                    colon_pos = strchr(item_json, ':');
                    if (colon_pos) *colon_pos = '.';
                    char hermes_key[384];
                    snprintf(hermes_key, sizeof(hermes_key), "%s:%s", cat_json, item_json);
                    stat_key = hermes_key;
                } else {
                    // Mid-era: flat JSON, cache key is the stage root_name verbatim.
                    cJSON *val = cJSON_GetObjectItem(player_stats_json, stage->root_name);
                    if (!cJSON_IsNumber(val)) continue;
                    player_value = val->valueint;
                    stat_key = stage->root_name;
                }

                (*hermes_cache)[uuid_prefix + stat_key] = player_value;
            }
        }
    }

    // Clean up this player's JSON
    cJSON_Delete(player_adv_json);
    cJSON_Delete(player_stats_json);
    cJSON_Delete(player_unlocks_json);
    free(uploaded_bytes); // LEGACY cache copy; no-op if not used.
}

// Background resolver state for ghost usernames. Only one resolver runs at a
// time; the worker snapshots unresolved ghost UUIDs, looks each up via Mojang
// off the main thread, then writes names back (matched by UUID under lobby_mutex).
static SDL_AtomicInt g_ghost_name_resolver_busy;

// The worker outlives the frame it was started from and dereferences g_coop_ctx after a blocking
// Mojang request, so it has to be joined before co-op state (and the process) is torn down. A
// detached thread still inside libcurl when main() returns faults on unloaded DLLs at shutdown.
static SDL_Thread *g_ghost_name_resolver_thread_handle = nullptr;
static SDL_AtomicInt g_ghost_name_resolver_cancel;

static int SDLCALL ghost_name_resolver_thread(void *) {
    if (!g_coop_ctx) {
        SDL_SetAtomicInt(&g_ghost_name_resolver_busy, 0);
        return 0;
    }

    // Snapshot the UUIDs that still need a name.
    char todo[COOP_MAX_LOBBY][48];
    int todo_n = 0;
    SDL_LockMutex(g_coop_ctx->lobby_mutex);
    for (int i = 0; i < g_coop_ctx->ghost_player_count && todo_n < COOP_MAX_LOBBY; i++) {
        if (!g_coop_ctx->ghost_players[i].name_resolved) {
            strncpy(todo[todo_n], g_coop_ctx->ghost_players[i].uuid, 47);
            todo[todo_n][47] = '\0';
            todo_n++;
        }
    }
    SDL_UnlockMutex(g_coop_ctx->lobby_mutex);

    for (int i = 0; i < todo_n; i++) {
        // Checked between requests so shutdown only ever waits out the one already in flight.
        if (SDL_GetAtomicInt(&g_ghost_name_resolver_cancel)) break;

        char name[64] = {0};
        bool ok = mojang_fetch_username_by_uuid(todo[i], name, sizeof(name));

        if (!g_coop_ctx) break;

        // Write the result back, matched by UUID (the index may have shifted).
        SDL_LockMutex(g_coop_ctx->lobby_mutex);
        for (int g = 0; g < g_coop_ctx->ghost_player_count; g++) {
            if (strcmp(g_coop_ctx->ghost_players[g].uuid, todo[i]) != 0) continue;
            if (ok) {
                strncpy(g_coop_ctx->ghost_players[g].username, name,
                        sizeof(g_coop_ctx->ghost_players[g].username) - 1);
                g_coop_ctx->ghost_players[g].username[sizeof(g_coop_ctx->ghost_players[g].username) - 1] = '\0';
                strncpy(g_coop_ctx->ghost_players[g].display_name, name,
                        sizeof(g_coop_ctx->ghost_players[g].display_name) - 1);
                g_coop_ctx->ghost_players[g].display_name[sizeof(g_coop_ctx->ghost_players[g].display_name) - 1] = '\0';
            }
            // Mark resolved either way: success fills the name, a 404/offline
            // account keeps the UUID-prefix fallback. Both stop further retries.
            g_coop_ctx->ghost_players[g].name_resolved = true;
            g_coop_ctx->ghosts_changed = true;
            break;
        }
        SDL_UnlockMutex(g_coop_ctx->lobby_mutex);
    }

    SDL_SetAtomicInt(&g_ghost_name_resolver_busy, 0);
    return 0;
}

// Kick the background username resolver if any ghost still lacks a real name and
// no resolver is already running. Cheap to call every refresh; it self-gates.
static void tracker_kick_ghost_name_resolver(void) {
    if (!g_coop_ctx) return;
    bool has_unresolved = false;
    SDL_LockMutex(g_coop_ctx->lobby_mutex);
    for (int i = 0; i < g_coop_ctx->ghost_player_count; i++) {
        if (!g_coop_ctx->ghost_players[i].name_resolved) {
            has_unresolved = true;
            break;
        }
    }
    SDL_UnlockMutex(g_coop_ctx->lobby_mutex);
    if (!has_unresolved) return;

    if (SDL_GetAtomicInt(&g_ghost_name_resolver_cancel)) return;

    if (SDL_CompareAndSwapAtomicInt(&g_ghost_name_resolver_busy, 0, 1)) {
        // Winning the CAS means the previous run has already finished, so this reaps its handle
        // without blocking rather than leaking it.
        if (g_ghost_name_resolver_thread_handle) {
            SDL_WaitThread(g_ghost_name_resolver_thread_handle, nullptr);
            g_ghost_name_resolver_thread_handle = nullptr;
        }
        g_ghost_name_resolver_thread_handle = SDL_CreateThread(ghost_name_resolver_thread,
                                                              "GhostNameResolver", nullptr);
        if (!g_ghost_name_resolver_thread_handle) {
            SDL_SetAtomicInt(&g_ghost_name_resolver_busy, 0); // spawn failed; allow retry
        }
    }
}

void tracker_shutdown_ghost_name_resolver(void) {
    SDL_SetAtomicInt(&g_ghost_name_resolver_cancel, 1);
    if (g_ghost_name_resolver_thread_handle) {
        SDL_WaitThread(g_ghost_name_resolver_thread_handle, nullptr);
        g_ghost_name_resolver_thread_handle = nullptr;
    }
}

// Host-only: scan the world save folder for player UUIDs that aren't in the
// live roster (settings->coop_players[]) and publish them as "ghost" players in
// g_coop_ctx->ghost_players[]. Covers mid-run disconnects and players who never
// joined via Advancely. Combined count (roster + ghosts) is capped at
// COOP_MAX_LOBBY, freshest files winning. Names start as a UUID-prefix fallback;
// a background worker resolves real usernames via Mojang.
void tracker_refresh_ghost_players(Tracker *t, const AppSettings *settings, MC_Version version) {
    if (!g_coop_ctx) return;

    // Receivers get their ghost roster from the host over the network (parsed into
    // ghost_players[] by parse_lobby_json); never run disk discovery or clear it here.
    if (settings->network_mode != NETWORK_HOST) return;

    // Ghosts only exist while actively hosting a lobby. COOP_NET_LISTENING covers
    // both direct and relay hosting (coop_net.cpp sets it for both). Outside that
    // — coop disabled or not connected — clear any ghosts so they never leak into
    // the combined progress when there is no lobby to explain them.
    bool actively_hosting = (coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING);
    if (!actively_hosting || !settings->coop_read_all_save_files) {
        SDL_LockMutex(g_coop_ctx->lobby_mutex);
        if (g_coop_ctx->ghost_player_count != 0) {
            g_coop_ctx->ghost_player_count = 0;
            g_coop_ctx->ghosts_changed = true;
        }
        SDL_UnlockMutex(g_coop_ctx->lobby_mutex);
        return;
    }

    char disc_uuids[COOP_MAX_LOBBY][48];
    uint64_t disc_mtimes[COOP_MAX_LOBBY];
    int disc_count = discover_save_folder_player_uuids(
        t->saves_path, version, t->world_name, 7,
        disc_uuids, disc_mtimes, COOP_MAX_LOBBY);

    // Drop any discovered UUID that is already a live roster player.
    // Sort the survivors by mtime (newest first) so the combined cap keeps the
    // freshest files when there are more candidates than free slots.
    std::vector<int> keep;
    keep.reserve(disc_count);
    for (int i = 0; i < disc_count; i++) {
        bool in_roster = false;
        for (int p = 0; p < settings->coop_player_count; p++) {
            if (strcmp(settings->coop_players[p].uuid, disc_uuids[i]) == 0) {
                in_roster = true;
                break;
            }
        }
        if (!in_roster) keep.push_back(i);
    }
    std::sort(keep.begin(), keep.end(), [&](int a, int b) { return disc_mtimes[a] > disc_mtimes[b]; });

    int free_slots = COOP_MAX_LOBBY - settings->coop_player_count;
    if (free_slots < 0) free_slots = 0;

    SDL_LockMutex(g_coop_ctx->lobby_mutex);
    int new_count = 0;
    for (size_t k = 0; k < keep.size() && new_count < free_slots; k++) {
        int i = keep[k];
        CoopGhostPlayer *g = &g_coop_ctx->ghost_players[new_count];

        // Preserve a prior entry's resolved name/skin if we've already looked it up.
        bool prev_resolved = false;
        char prev_username[64] = {0};
        char prev_display[64] = {0};
        bool prev_offline = false;
        for (int e = 0; e < g_coop_ctx->ghost_player_count; e++) {
            if (strcmp(g_coop_ctx->ghost_players[e].uuid, disc_uuids[i]) == 0) {
                prev_resolved = g_coop_ctx->ghost_players[e].name_resolved;
                strncpy(prev_username, g_coop_ctx->ghost_players[e].username, sizeof(prev_username) - 1);
                strncpy(prev_display, g_coop_ctx->ghost_players[e].display_name, sizeof(prev_display) - 1);
                prev_offline = g_coop_ctx->ghost_players[e].is_offline;
                break;
            }
        }

        memset(g, 0, sizeof(*g));
        strncpy(g->uuid, disc_uuids[i], sizeof(g->uuid) - 1);
        g->last_file_mtime_ms = disc_mtimes[i];
        g->name_resolved = prev_resolved;
        g->is_offline = prev_offline;
        if (prev_resolved) {
            strncpy(g->username, prev_username, sizeof(g->username) - 1);
            strncpy(g->display_name, prev_display, sizeof(g->display_name) - 1);
        } else {
            // UUID-prefix fallback until Mojang/Hermes resolution fills it in.
            char prefix[16];
            snprintf(prefix, sizeof(prefix), "%.8s", disc_uuids[i]);
            snprintf(g->username, sizeof(g->username), "%s", prefix);
            snprintf(g->display_name, sizeof(g->display_name), "%s", prefix);
        }
        new_count++;
    }

    bool changed = (new_count != g_coop_ctx->ghost_player_count);
    g_coop_ctx->ghost_player_count = new_count;
    if (changed) g_coop_ctx->ghosts_changed = true;
    SDL_UnlockMutex(g_coop_ctx->lobby_mutex);

    log_message(LOG_INFO, "[TRACKER] Ghost discovery: %d on-disk UUID(s), %d ghost(s) after roster filter + cap.\n",
                disc_count, new_count);
    for (int i = 0; i < new_count; i++) {
        log_message(LOG_INFO, "[TRACKER]   ghost[%d] uuid=%s name=%s\n",
                    i, g_coop_ctx->ghost_players[i].uuid, g_coop_ctx->ghost_players[i].display_name);
    }

    // Resolve UUID-prefix placeholder names into real usernames in the background.
    tracker_kick_ghost_name_resolver();
}

void tracker_update_coop_merged(Tracker *t, const AppSettings *settings) {
    if (!t || !t->template_data || !settings) return;

    MC_Version version = settings_get_version_from_string(settings->version_str);

    // Detect world changes (same as tracker_update)
    if (!world_names_match(t->world_name, t->template_data->last_known_world_name)) {
        tracker_save_notes(t, settings);
        tracker_reset_progress_on_world_change(t, settings);
        tracker_update_notes_path(t, settings);
        tracker_load_notes(t, settings);
        t->notes_widget_id_counter++;
    }
    strncpy(t->template_data->last_known_world_name, t->world_name,
            sizeof(t->template_data->last_known_world_name) - 1);
    t->template_data->last_known_world_name[sizeof(t->template_data->last_known_world_name) - 1] = '\0';

    // 1. Reset all progress to zero before merging
    coop_reset_template_progress(t, t->template_data);

    // Resolve per-advancement owner assignments from settings onto each complex
    // advancement so the merge functions can scope it to a single player. Empty =
    // unassigned (default "most criteria wins"). Only complex advancements qualify.
    for (int i = 0; i < t->template_data->advancement_count; i++) {
        TrackableCategory *adv = t->template_data->advancements[i];
        adv->assigned_owner_uuid[0] = '\0';
        if (adv->criteria_count > 0 && !adv->is_recipe) {
            const char *owner = coop_get_advancement_owner(settings, adv->root_name);
            if (owner && owner[0] != '\0') {
                strncpy(adv->assigned_owner_uuid, owner, sizeof(adv->assigned_owner_uuid) - 1);
                adv->assigned_owner_uuid[sizeof(adv->assigned_owner_uuid) - 1] = '\0';
            }
        }
    }

    // CRAFTMINE (25w14) ONLY: unlocks merge with AND semantics — pre-init all
    // unlocks to done=true; each player's merge flips them false if they're missing.
    if (version == MC_VERSION_25W14CRAFTMINE) {
        for (int i = 0; i < t->template_data->unlock_count; i++) {
            if (t->template_data->unlocks[i]) t->template_data->unlocks[i]->done = true;
        }
    }

    // Clear the Hermes per-player stat cache — the file-based merge is authoritative.
    // It will be re-seeded below with each player's values from their JSON files.
    auto *hermes_cache = t->hermes_coop_stat_cache
                             ? static_cast<std::unordered_map<std::string, int> *>(t->hermes_coop_stat_cache)
                             : nullptr;
    if (hermes_cache) hermes_cache->clear();
    // Same for the Calculated Stat ingredient values: re-stored from each merged player's file below.
    if (auto *calc_store = static_cast<CalcPlayerStore *>(t->calc_player_store)) calc_store->clear();

    // Reset the per-player advancement-file mtimes — repopulated per player below so the
    // Hermes replay knows how recently each player's game files were written (disk authority).
    if (auto *adv_mtimes = static_cast<std::unordered_map<std::string, uint64_t> *>(t->hermes_adv_mtime_by_uuid)) {
        adv_mtimes->clear();
    }

    // 2. Iterate over all players in the roster and merge their data
    for (int p = 0; p < settings->coop_player_count; p++) {
        const CoopPlayer *player = &settings->coop_players[p];
        coop_merge_one_player_from_disk(t, settings, version, player->uuid, player->username, hermes_cache, false);
    }

    // 2b. Merge ghost players (disconnected / non-Advancely UUIDs found on disk).
    // Snapshot the ghost roster under lobby_mutex into a local array first, then
    // merge outside the lock (the merge reads files and is not lock-sensitive).
    // Skip any ghost UUID that also appears in the live roster to avoid double
    // counting (the roster loop above already merged it).
    if (settings->coop_read_all_save_files && g_coop_ctx) {
        struct GhostMergeEntry {
            char uuid[48];
            char username[64];
        };
        GhostMergeEntry ghost_snapshot[COOP_MAX_LOBBY];
        int ghost_n = 0;
        SDL_LockMutex(g_coop_ctx->lobby_mutex);
        for (int gi = 0; gi < g_coop_ctx->ghost_player_count && ghost_n < COOP_MAX_LOBBY; gi++) {
            strncpy(ghost_snapshot[ghost_n].uuid, g_coop_ctx->ghost_players[gi].uuid, 47);
            ghost_snapshot[ghost_n].uuid[47] = '\0';
            strncpy(ghost_snapshot[ghost_n].username, g_coop_ctx->ghost_players[gi].username, 63);
            ghost_snapshot[ghost_n].username[63] = '\0';
            ghost_n++;
        }
        SDL_UnlockMutex(g_coop_ctx->lobby_mutex);

        for (int gi = 0; gi < ghost_n; gi++) {
            bool in_roster = false;
            for (int p = 0; p < settings->coop_player_count; p++) {
                if (strcmp(settings->coop_players[p].uuid, ghost_snapshot[gi].uuid) == 0) {
                    in_roster = true;
                    break;
                }
            }
            if (in_roster) continue;
            coop_merge_one_player_from_disk(t, settings, version,
                                            ghost_snapshot[gi].uuid, ghost_snapshot[gi].username, hermes_cache, false);
        }
    }

    // 3. Finalize after all players are merged
    cJSON *settings_json = cJSON_from_file(get_settings_file_path());
    tracker_load_stat_stage_baselines(t, settings_json);

    coop_finalize_advancements(t->template_data);
    // All-Players view: ANY_PLAYER => OR across all UUIDs; HOST_ONLY => host subtree only.
    const char *stat_uuid = (settings->coop_stat_checkbox == COOP_STAT_CHECKBOX_ANY_PLAYER)
                                ? nullptr
                                : settings->local_player.uuid;
    coop_finalize_stats(t->template_data, settings_json, stat_uuid);
    coop_finalize_multi_stage(t);
    if (version == MC_VERSION_25W14CRAFTMINE) coop_finalize_unlocks(t->template_data);

    const char *custom_uuid = (settings->coop_custom_goal_mode == COOP_CUSTOM_ANY_PLAYER)
                                  ? nullptr
                                  : settings->local_player.uuid;
    tracker_update_custom_progress(t, settings_json, settings, custom_uuid);

    // Fixed-point iteration for linked goals
    {
        bool changed;
        int guard = 0;
        do {
            changed = tracker_update_custom_goal_linked_goals(t);
            changed |= tracker_update_stat_linked_goals(t);
            changed |= tracker_update_counter_goals(t);
            changed |= coop_finalize_multi_stage(t);
        } while (changed && ++guard < 32);
    }

    // A player who just reached a stage that counts from when it was reached now owns a zero point.
    if (t->stat_stage_baselines_dirty) tracker_flush_stat_stage_baselines(t);

    // Preserve prior completion latch for the All-Players view so the frozen
    // timer doesn't re-freeze to the latest play time on every merge cycle.
    if (t->coop_latched_run_completed[0]) {
        t->template_data->run_completed = true;
        t->template_data->frozen_play_time_ticks = t->coop_latched_frozen_ticks[0];
        t->template_data->frozen_ticks_pending = t->coop_latched_frozen_pending[0];
    }
    tracker_calculate_overall_progress(t, version, settings);
    tracker_refresh_igt(t, settings);
    t->coop_latched_run_completed[0] = t->template_data->run_completed;
    t->coop_latched_frozen_ticks[0] = t->template_data->frozen_play_time_ticks;
    t->coop_latched_frozen_pending[0] = t->template_data->frozen_ticks_pending;

    cJSON_Delete(settings_json);
}

void tracker_update_coop_single_player(Tracker *t, const AppSettings *settings, int player_idx) {
    if (!t || !t->template_data || !settings) return;
    if (player_idx < 0 || player_idx >= settings->coop_player_count) return;

    MC_Version version = settings_get_version_from_string(settings->version_str);

    // Reset all progress to zero
    coop_reset_template_progress(t, t->template_data);

    // Merge only the selected player
    const CoopPlayer *player = &settings->coop_players[player_idx];

    char player_adv_path[MAX_PATH_LENGTH];
    char player_stats_path[MAX_PATH_LENGTH];
    char player_unlocks_path[MAX_PATH_LENGTH];

    find_player_data_files_for_uuid(
        t->saves_path, version, settings->using_stats_per_world_legacy,
        t->world_name, player->uuid, player->username,
        player_adv_path, player_stats_path, player_unlocks_path, MAX_PATH_LENGTH
    );

    cJSON *player_adv_json = (player_adv_path[0] != '\0') ? cJSON_from_file(player_adv_path) : nullptr;
    cJSON *player_stats_json = (player_stats_path[0] != '\0') ? cJSON_from_file(player_stats_path) : nullptr;
    cJSON *player_unlocks_json = (player_unlocks_path[0] != '\0') ? cJSON_from_file(player_unlocks_path) : nullptr;

    // LEGACY (<=1.6.4) ONLY: for non-host players, override the stats JSON with
    // whatever the receiver uploaded over the wire (see tracker_update_coop_merged).
    void *uploaded_bytes = nullptr;
    if (version <= MC_VERSION_1_6_4 && g_coop_ctx &&
        strcmp(player->uuid, settings->local_player.uuid) != 0) {
        uint32_t uploaded_size = 0;
        if (coop_net_get_legacy_stats_upload(g_coop_ctx, player->uuid,
                                             &uploaded_bytes, &uploaded_size,
                                             nullptr, 0)) {
            cJSON *parsed = cJSON_ParseWithLength((const char *) uploaded_bytes,
                                                  (size_t) uploaded_size);
            if (parsed) {
                cJSON_Delete(player_stats_json);
                player_stats_json = parsed;
            }
        }
    }

    if (version <= MC_VERSION_1_6_4) {
        coop_merge_achievements_legacy(t->template_data, player_stats_json, nullptr, player->uuid);
        coop_merge_stats_legacy(t->template_data, player_stats_json, settings->coop_stat_merge, nullptr, player->uuid);
    } else if (version >= MC_VERSION_1_7_2 && version <= MC_VERSION_1_11_2) {
        coop_merge_achievements_mid(t->template_data, player_stats_json, player->uuid);
        coop_merge_stats_mid(t->template_data, player_stats_json, settings->coop_stat_merge, player->uuid);
    } else if (version >= MC_VERSION_1_12 && version <= MC_VERSION_1_12_2) {
        coop_merge_advancements_modern(t->template_data, player_adv_json, player->uuid);
        coop_merge_stats_mid(t->template_data, player_stats_json, settings->coop_stat_merge, player->uuid);
    } else if (version >= MC_VERSION_1_13) {
        coop_merge_advancements_modern(t->template_data, player_adv_json, player->uuid);
        coop_merge_stats_modern(t->template_data, player_stats_json, settings->coop_stat_merge, version, player->uuid);
    }
    coop_store_calc_values(t, player->uuid, player_stats_json, version);
    coop_merge_calc_stats(t, player->uuid, settings->coop_stat_merge);

    // CRAFTMINE ONLY: single-player view mirrors that player's unlocks as-is.
    if (version == MC_VERSION_25W14CRAFTMINE) {
        coop_apply_unlocks_single_player(t->template_data, player_unlocks_json);
        coop_finalize_unlocks(t->template_data);
    }

    coop_merge_multi_stage(t, player->uuid, t->template_data, player_adv_json, player_stats_json,
                           player_unlocks_json, version);

    cJSON_Delete(player_adv_json);
    cJSON_Delete(player_stats_json);
    cJSON_Delete(player_unlocks_json);
    free(uploaded_bytes); // LEGACY cache copy; no-op if not used.

    // Finalize
    cJSON *settings_json = cJSON_from_file(get_settings_file_path());
    tracker_load_stat_stage_baselines(t, settings_json);

    coop_finalize_advancements(t->template_data);
    coop_finalize_stats(t->template_data, settings_json, player->uuid);
    coop_finalize_multi_stage(t);

    tracker_update_custom_progress(t, settings_json, settings, player->uuid); {
        bool changed;
        int guard = 0;
        do {
            changed = tracker_update_custom_goal_linked_goals(t);
            changed |= tracker_update_stat_linked_goals(t);
            changed |= tracker_update_counter_goals(t);
            changed |= coop_finalize_multi_stage(t);
        } while (changed && ++guard < 32);
    }

    // A player who just reached a stage that counts from when it was reached now owns a zero point.
    if (t->stat_stage_baselines_dirty) tracker_flush_stat_stage_baselines(t);

    // Preserve prior completion latch for this per-player view so the frozen
    // timer doesn't re-freeze to the latest play time on every merge cycle.
    int slot = player_idx + 1;
    if (slot >= 0 && slot < MAX_COOP_PLAYERS + 1) {
        if (t->coop_latched_run_completed[slot]) {
            t->template_data->run_completed = true;
            t->template_data->frozen_play_time_ticks = t->coop_latched_frozen_ticks[slot];
            t->template_data->frozen_ticks_pending = t->coop_latched_frozen_pending[slot];
        }
    }
    tracker_calculate_overall_progress(t, version, settings);
    tracker_refresh_igt(t, settings);
    if (slot >= 0 && slot < MAX_COOP_PLAYERS + 1) {
        t->coop_latched_run_completed[slot] = t->template_data->run_completed;
        t->coop_latched_frozen_ticks[slot] = t->template_data->frozen_play_time_ticks;
        t->coop_latched_frozen_pending[slot] = t->template_data->frozen_ticks_pending;
    }

    cJSON_Delete(settings_json);
}

void tracker_update_coop_single_player_by_uuid(Tracker *t, const AppSettings *settings,
                                               const char *uuid, const char *username) {
    if (!t || !t->template_data || !settings || !uuid || uuid[0] == '\0') return;

    MC_Version version = settings_get_version_from_string(settings->version_str);

    coop_reset_template_progress(t, t->template_data);

    // Merge just this UUID. Pass nullptr for the Hermes cache: this is a transient
    // display rebuild, and seeding the cumulative cache here would corrupt the
    // All-Players merged view's per-UUID deltas.
    coop_merge_one_player_from_disk(t, settings, version, uuid, username ? username : "", nullptr, true);

    cJSON *settings_json = cJSON_from_file(get_settings_file_path());
    tracker_load_stat_stage_baselines(t, settings_json);
    coop_finalize_advancements(t->template_data);
    coop_finalize_stats(t->template_data, settings_json, uuid);
    coop_finalize_multi_stage(t);
    if (version == MC_VERSION_25W14CRAFTMINE) coop_finalize_unlocks(t->template_data);

    tracker_update_custom_progress(t, settings_json, settings, uuid); {
        bool changed;
        int guard = 0;
        do {
            changed = tracker_update_custom_goal_linked_goals(t);
            changed |= tracker_update_stat_linked_goals(t);
            changed |= tracker_update_counter_goals(t);
            changed |= coop_finalize_multi_stage(t);
        } while (changed && ++guard < 32);
    }

    // A player who just reached a stage that counts from when it was reached now owns a zero point.
    if (t->stat_stage_baselines_dirty) tracker_flush_stat_stage_baselines(t);

    tracker_calculate_overall_progress(t, version, settings);
    tracker_refresh_igt(t, settings);
    cJSON_Delete(settings_json);
}

void tracker_stamp_solo_coop_contributor(Tracker *t, const char *uuid) {
    if (!t || !t->template_data || !uuid || uuid[0] == '\0') return;
    TemplateData *td = t->template_data;

    for (int i = 0; i < td->advancement_count; i++) {
        TrackableCategory *adv = td->advancements[i];
        if (!adv) continue;
        bool credit = (adv->criteria_count == 0) ? adv->done : (adv->completed_criteria_count > 0);
        if (credit) {
            strncpy(adv->first_contributor_uuid, uuid,
                    sizeof(adv->first_contributor_uuid) - 1);
            adv->first_contributor_uuid[sizeof(adv->first_contributor_uuid) - 1] = '\0';
        } else {
            adv->first_contributor_uuid[0] = '\0';
        }
    }

    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *stat_cat = td->stats[i];
        if (!stat_cat) continue;
        if (stat_cat->is_manually_completed) {
            strncpy(stat_cat->manual_completer_uuid, uuid,
                    sizeof(stat_cat->manual_completer_uuid) - 1);
            stat_cat->manual_completer_uuid[sizeof(stat_cat->manual_completer_uuid) - 1] = '\0';
        } else {
            stat_cat->manual_completer_uuid[0] = '\0';
        }
        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub = stat_cat->criteria[j];
            if (!sub) continue;
            if (sub->progress != 0) {
                strncpy(sub->highest_contributor_uuid, uuid,
                        sizeof(sub->highest_contributor_uuid) - 1);
                sub->highest_contributor_uuid[sizeof(sub->highest_contributor_uuid) - 1] = '\0';
            } else {
                sub->highest_contributor_uuid[0] = '\0';
            }
            if (sub->is_manually_completed) {
                strncpy(sub->manual_completer_uuid, uuid,
                        sizeof(sub->manual_completer_uuid) - 1);
                sub->manual_completer_uuid[sizeof(sub->manual_completer_uuid) - 1] = '\0';
            } else {
                sub->manual_completer_uuid[0] = '\0';
            }
        }
    }
}

void tracker_apply_coop_mods(Tracker *t, const AppSettings *settings,
                             const CoopCustomGoalModMsg *mods, int mod_count) {
    if (!t || !t->template_data || !settings || mod_count <= 0) return;

    TemplateData *td = t->template_data;

    // Persist each mod to the source player's per-UUID subtree in settings.json.
    // We do NOT mutate template_data.progress/is_manually_completed here: template_data
    // may be a merged/filtered view (e.g. "All Players" sum), so incrementing its
    // progress and writing that back under source_uuid would corrupt per-player state.
    // The caller forces a full update after this call, which re-reads settings.json
    // and rebuilds merged + per-player snapshots correctly.
    cJSON *root = cJSON_from_file(get_settings_file_path());
    if (!root) root = cJSON_CreateObject();
    if (!root) return;

    for (int m = 0; m < mod_count; m++) {
        const CoopCustomGoalModMsg *mod = &mods[m];
        if (mod->source_uuid[0] == '\0') continue;

        // Classify: custom goal vs stat checkbox.
        TrackableItem *cg_item = nullptr;
        if (mod->parent_root_name[0] == '\0') {
            for (int i = 0; i < td->custom_goal_count; i++) {
                TrackableItem *it = td->custom_goals[i];
                if (it && strcmp(it->root_name, mod->goal_root_name) == 0) {
                    cg_item = it;
                    break;
                }
            }
        }
        bool is_custom_goal = (cg_item != nullptr);

        const char *section = is_custom_goal ? "custom_progress" : "stat_progress_override";
        cJSON *section_root = cJSON_GetObjectItem(root, section);
        if (!cJSON_IsObject(section_root)) {
            cJSON_DeleteItemFromObject(root, section);
            section_root = cJSON_AddObjectToObject(root, section);
        }
        cJSON *uuid_obj = settings_get_player_progress_subobj(
            section_root, mod->source_uuid, settings->local_player.uuid);
        if (!uuid_obj) continue;

        if (is_custom_goal) {
            // Read the source player's previous value, apply the action, write back.
            cJSON *prev = cJSON_GetObjectItem(uuid_obj, mod->goal_root_name);
            if (cg_item->goal == -1) {
                // Target -1: structured {completed, progress} so the toggle and counter
                // stay independent. Read previous values from the new object schema,
                // falling back to the legacy bool/number forms.
                bool prev_completed = false;
                int prev_progress = 0;
                if (cJSON_IsObject(prev)) {
                    cJSON *pc = cJSON_GetObjectItem(prev, "completed");
                    cJSON *pp = cJSON_GetObjectItem(prev, "progress");
                    prev_completed = cJSON_IsBool(pc) && cJSON_IsTrue(pc);
                    if (cJSON_IsNumber(pp)) prev_progress = pp->valueint;
                } else if (cJSON_IsBool(prev)) {
                    prev_completed = cJSON_IsTrue(prev);
                } else if (cJSON_IsNumber(prev)) {
                    prev_progress = prev->valueint;
                }

                bool new_completed = prev_completed;
                int new_progress = prev_progress;
                if (mod->action == COOP_MOD_TOGGLE) {
                    new_completed = !prev_completed;
                } else if (mod->action == COOP_MOD_INCREMENT) {
                    new_progress = prev_progress + 1;
                } else if (mod->action == COOP_MOD_DECREMENT) {
                    new_progress = prev_progress - 1;
                } else if (mod->action == COOP_MOD_SET_VALUE) {
                    new_progress = mod->value;
                }

                cJSON *obj = cJSON_CreateObject();
                cJSON_AddBoolToObject(obj, "completed", new_completed);
                cJSON_AddNumberToObject(obj, "progress", new_progress);
                cJSON_DeleteItemFromObject(uuid_obj, mod->goal_root_name);
                cJSON_AddItemToObject(uuid_obj, mod->goal_root_name, obj);
            } else if (cg_item->goal > 0) {
                // Bounded counter.
                int cur = cJSON_IsNumber(prev) ? prev->valueint : 0;
                int nv = cur;
                if (mod->action == COOP_MOD_INCREMENT) nv = cur + 1;
                else if (mod->action == COOP_MOD_DECREMENT) nv = cur - 1;
                else if (mod->action == COOP_MOD_SET_VALUE) nv = mod->value;
                cJSON_DeleteItemFromObject(uuid_obj, mod->goal_root_name);
                cJSON_AddItemToObject(uuid_obj, mod->goal_root_name, cJSON_CreateNumber(nv));
            } else {
                // Simple toggle.
                if (mod->action == COOP_MOD_TOGGLE) {
                    bool prev_bool = cJSON_IsBool(prev) && cJSON_IsTrue(prev);
                    cJSON_DeleteItemFromObject(uuid_obj, mod->goal_root_name);
                    cJSON_AddItemToObject(uuid_obj, mod->goal_root_name, cJSON_CreateBool(!prev_bool));
                }
            }
        } else {
            // Stat checkbox: toggle the stored boolean for this player+key.
            if (mod->action != COOP_MOD_TOGGLE) continue;
            char key[512];
            if (mod->parent_root_name[0] != '\0') {
                snprintf(key, sizeof(key), "%s.criteria.%s",
                         mod->parent_root_name, mod->goal_root_name);
            } else {
                snprintf(key, sizeof(key), "%s", mod->goal_root_name);
            }
            cJSON *prev = cJSON_GetObjectItem(uuid_obj, key);
            bool prev_bool = cJSON_IsBool(prev) && cJSON_IsTrue(prev);
            cJSON_DeleteItemFromObject(uuid_obj, key);
            cJSON_AddItemToObject(uuid_obj, key, cJSON_CreateBool(!prev_bool));
        }
    }

    SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
    if (!cJSON_write_to_file_atomic(get_settings_file_path(), root)) {
        log_message(LOG_ERROR, "[TRACKER] Failed to write settings file for coop mod write.\n");
    }
    cJSON_Delete(root);
}

// ---- Pending-mod tracking (receiver merge skip + host batched save) ----
//
// Two mechanisms with different goals share this section:
//   (a) receiver: keep optimistic clicks visible until the host echoes back,
//       even if a STATE_UPDATE arrives mid-flight (Hermes-fresh case).
//   (b) host: avoid per-click settings.json rewrites that stall the UI thread
//       when the user spams a counter while panning the camera.
//
// (a) is a small fixed-size linear array (lookup is O(N) with N<=32 — fine for
// per-click and per-merged-item costs). (b) is a producer/consumer queue.
struct PendingViewMod {
    char parent_root[192];
    char goal_root[192];
    Uint32 expiry_ms;
};

static PendingViewMod g_pending_view_mods[32];
static int g_pending_view_mod_count = 0;
static SDL_Mutex *g_pending_view_mods_mutex = nullptr;

static CoopCustomGoalModMsg g_host_pending_mods[256];
static int g_host_pending_mod_count = 0;
static SDL_Mutex *g_host_pending_mods_mutex = nullptr;

static void ensure_pending_mutexes(void) {
    if (!g_pending_view_mods_mutex) g_pending_view_mods_mutex = SDL_CreateMutex();
    if (!g_host_pending_mods_mutex) g_host_pending_mods_mutex = SDL_CreateMutex();
}

void tracker_pending_mod_register(const char *parent_root, const char *goal_root,
                                  uint32_t ttl_ms) {
    if (!goal_root || !goal_root[0]) return;
    ensure_pending_mutexes();
    SDL_LockMutex(g_pending_view_mods_mutex);
    Uint32 now = SDL_GetTicks();
    Uint32 expiry = now + (ttl_ms > 0 ? ttl_ms : 2000);
    const char *p = parent_root ? parent_root : "";
    int slot = -1;
    for (int i = 0; i < g_pending_view_mod_count; i++) {
        if (strcmp(g_pending_view_mods[i].parent_root, p) == 0 &&
            strcmp(g_pending_view_mods[i].goal_root, goal_root) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        // Compact expired entries before appending.
        int w = 0;
        for (int r = 0; r < g_pending_view_mod_count; r++) {
            if (g_pending_view_mods[r].expiry_ms > now) {
                if (w != r) g_pending_view_mods[w] = g_pending_view_mods[r];
                w++;
            }
        }
        g_pending_view_mod_count = w;
        if (g_pending_view_mod_count < (int) (sizeof(g_pending_view_mods) / sizeof(g_pending_view_mods[0]))) {
            slot = g_pending_view_mod_count++;
        }
    }
    if (slot >= 0) {
        strncpy(g_pending_view_mods[slot].parent_root, p,
                sizeof(g_pending_view_mods[slot].parent_root) - 1);
        g_pending_view_mods[slot].parent_root[sizeof(g_pending_view_mods[slot].parent_root) - 1] = '\0';
        strncpy(g_pending_view_mods[slot].goal_root, goal_root,
                sizeof(g_pending_view_mods[slot].goal_root) - 1);
        g_pending_view_mods[slot].goal_root[sizeof(g_pending_view_mods[slot].goal_root) - 1] = '\0';
        g_pending_view_mods[slot].expiry_ms = expiry;
    }
    SDL_UnlockMutex(g_pending_view_mods_mutex);
}

bool tracker_pending_mod_should_skip(const char *parent_root, const char *goal_root) {
    if (!goal_root || !goal_root[0]) return false;
    if (!g_pending_view_mods_mutex) return false; // never registered
    SDL_LockMutex(g_pending_view_mods_mutex);
    Uint32 now = SDL_GetTicks();
    const char *p = parent_root ? parent_root : "";
    bool skip = false;
    for (int i = 0; i < g_pending_view_mod_count; i++) {
        if (g_pending_view_mods[i].expiry_ms <= now) continue;
        if (strcmp(g_pending_view_mods[i].parent_root, p) == 0 &&
            strcmp(g_pending_view_mods[i].goal_root, goal_root) == 0) {
            skip = true;
            break;
        }
    }
    SDL_UnlockMutex(g_pending_view_mods_mutex);
    return skip;
}

void tracker_queue_host_mod(const CoopCustomGoalModMsg *mod) {
    if (!mod) return;
    ensure_pending_mutexes();
    SDL_LockMutex(g_host_pending_mods_mutex);
    if (g_host_pending_mod_count <
        (int) (sizeof(g_host_pending_mods) / sizeof(g_host_pending_mods[0]))) {
        g_host_pending_mods[g_host_pending_mod_count++] = *mod;
    }
    SDL_UnlockMutex(g_host_pending_mods_mutex);
}

int tracker_drain_host_mods(CoopCustomGoalModMsg *out, int max_mods) {
    if (!out || max_mods <= 0) return 0;
    if (!g_host_pending_mods_mutex) return 0;
    SDL_LockMutex(g_host_pending_mods_mutex);
    int count = g_host_pending_mod_count;
    if (count > max_mods) count = max_mods;
    if (count > 0) {
        memcpy(out, g_host_pending_mods, count * sizeof(CoopCustomGoalModMsg));
        int remaining = g_host_pending_mod_count - count;
        if (remaining > 0) {
            memmove(g_host_pending_mods, &g_host_pending_mods[count],
                    remaining * sizeof(CoopCustomGoalModMsg));
        }
        g_host_pending_mod_count = remaining;
    }
    SDL_UnlockMutex(g_host_pending_mods_mutex);
    return count;
}

void tracker_apply_mod_to_view(Tracker *t, const CoopCustomGoalModMsg *mod) {
    if (!t || !t->template_data || !mod) return;
    TemplateData *td = t->template_data;

    if (mod->parent_root_name[0] != '\0') {
        // Stat criterion
        for (int i = 0; i < td->stat_count; i++) {
            TrackableCategory *cat = td->stats[i];
            if (!cat || strcmp(cat->root_name, mod->parent_root_name) != 0) continue;
            for (int j = 0; j < cat->criteria_count; j++) {
                TrackableItem *crit = cat->criteria[j];
                if (!crit || strcmp(crit->root_name, mod->goal_root_name) != 0) continue;
                if (mod->action == COOP_MOD_TOGGLE) {
                    crit->is_manually_completed = !crit->is_manually_completed;
                    bool nat = (crit->goal > 0 && crit->progress >= crit->goal);
                    crit->done = crit->is_manually_completed || nat;
                    cat->completed_criteria_count = 0;
                    for (int k = 0; k < cat->criteria_count; k++) {
                        if (cat->criteria[k]->done) cat->completed_criteria_count++;
                    }
                    bool all_done = (cat->criteria_count > 0 &&
                                     cat->completed_criteria_count >= cat->criteria_count);
                    cat->done = cat->is_manually_completed || all_done;
                }
                return;
            }
            return;
        }
        return;
    }

    // No parent: custom goal first, then top-level stat checkbox.
    for (int i = 0; i < td->custom_goal_count; i++) {
        TrackableItem *it = td->custom_goals[i];
        if (!it || strcmp(it->root_name, mod->goal_root_name) != 0) continue;
        switch (mod->action) {
            case COOP_MOD_TOGGLE:
                it->is_manually_completed = !it->is_manually_completed;
                if (it->is_manually_completed) {
                    it->done = true;
                } else {
                    it->done = (it->goal > 0 && it->progress >= it->goal);
                }
                if (it->goal == 0 || it->goal == 1) it->progress = it->done ? 1 : 0;
                break;
            case COOP_MOD_INCREMENT:
                it->progress++;
                if (it->goal > 0) it->done = (it->progress >= it->goal);
                break;
            case COOP_MOD_DECREMENT:
                it->progress--;
                if (it->goal > 0) it->done = (it->progress >= it->goal);
                break;
            case COOP_MOD_SET_VALUE:
                if (it->goal == 0) break;
                it->progress = mod->value;
                if (it->goal > 0) it->done = (it->progress >= it->goal);
                break;
            default:
                break;
        }
        return;
    }

    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *cat = td->stats[i];
        if (!cat || strcmp(cat->root_name, mod->goal_root_name) != 0) continue;
        if (mod->action == COOP_MOD_TOGGLE) {
            cat->is_manually_completed = !cat->is_manually_completed;
            for (int j = 0; j < cat->criteria_count; j++) {
                TrackableItem *crit = cat->criteria[j];
                bool nat = (crit->goal > 0 && crit->progress >= crit->goal);
                crit->done = cat->is_manually_completed || crit->is_manually_completed || nat;
            }
            cat->completed_criteria_count = 0;
            for (int k = 0; k < cat->criteria_count; k++) {
                if (cat->criteria[k]->done) cat->completed_criteria_count++;
            }
            bool all_done = (cat->criteria_count > 0 &&
                             cat->completed_criteria_count >= cat->criteria_count);
            cat->done = cat->is_manually_completed || all_done;
        }
        return;
    }
}

// UNUSED
void tracker_render(Tracker *t, const AppSettings *settings) {
    (void) t;
    (void) settings;
}

// END OF NON-STATIC FUNCTIONS ------------------------------------

// -------------------------------------------- TRACKER RENDERING START --------------------------------------------

// START OF STATIC FUNCTIONS ------------------------------------

// Computes the pixel offset to apply when rendering an element based on its anchor point.
// For TOP_LEFT (default), the offset is (0,0). For CENTER, it shifts by (-width/2, -height/2), etc.
// The element_width and element_height are in world coordinates (pre-zoom).
static ImVec2 get_anchor_offset(AnchorPoint anchor, float element_width, float element_height) {
    float offset_x = 0.0f;
    float offset_y = 0.0f;

    switch (anchor) {
        case ANCHOR_TOP_LEFT: break;
        case ANCHOR_TOP_CENTER: offset_x = -element_width * 0.5f;
            break;
        case ANCHOR_TOP_RIGHT: offset_x = -element_width;
            break;
        case ANCHOR_CENTER_LEFT: offset_y = -element_height * 0.5f;
            break;
        case ANCHOR_CENTER: offset_x = -element_width * 0.5f;
            offset_y = -element_height * 0.5f;
            break;
        case ANCHOR_CENTER_RIGHT: offset_x = -element_width;
            offset_y = -element_height * 0.5f;
            break;
        case ANCHOR_BOTTOM_LEFT: offset_y = -element_height;
            break;
        case ANCHOR_BOTTOM_CENTER: offset_x = -element_width * 0.5f;
            offset_y = -element_height;
            break;
        case ANCHOR_BOTTOM_RIGHT: offset_x = -element_width;
            offset_y = -element_height;
            break;
    }

    return ImVec2(offset_x, offset_y);
}

// True if the screen-space rect [mn, mx] overlaps the display at all. Used for per-element
// culling: a draw is skipped only when its exact rect lies fully outside the viewport.
static bool rect_on_screen(const ImVec2 &mn, const ImVec2 &mx, const ImVec2 &display_size) {
    return !(mn.x > display_size.x || mx.x < 0.0f || mn.y > display_size.y || mx.y < 0.0f);
}

// Cursor-reveal test: when the reveal mode is on, returns true only if the screen-space rect
// [mn, mx] lies within radius_px of the mouse (measured from the rect centre). Always true when
// the mode is off, so callers can fold it straight into their existing visibility test.
static bool rect_in_reveal_radius(const ImVec2 &mn, const ImVec2 &mx, bool enabled, float radius_px) {
    if (!enabled) return true;
    ImVec2 m = ImGui::GetIO().MousePos;
    float cx = (mn.x + mx.x) * 0.5f;
    float cy = (mn.y + mx.y) * 0.5f;
    float dx = m.x - cx;
    float dy = m.y - cy;
    return (dx * dx + dy * dy) <= radius_px * radius_px;
}

// Cursor-reveal test against a single point: true when the mode is off, or when pt lies within
// radius_px of the mouse.
static bool point_in_reveal_radius(const ImVec2 &pt, bool enabled, float radius_px) {
    if (!enabled) return true;
    ImVec2 m = ImGui::GetIO().MousePos;
    float dx = m.x - pt.x;
    float dy = m.y - pt.y;
    return (dx * dx + dy * dy) <= radius_px * radius_px;
}

// Returns the screen-space anchor point of rect [mn, mx] for the given anchor. This is the same
// reference point the template editor uses for an element's coordinates, so text reveals when the
// cursor reaches where the text is anchored rather than when it sweeps past the text's mid-point.
static ImVec2 rect_anchor_point(const ImVec2 &mn, const ImVec2 &mx, AnchorPoint anchor) {
    float cx = (mn.x + mx.x) * 0.5f;
    float cy = (mn.y + mx.y) * 0.5f;
    float x = cx, y = cy;
    switch (anchor) {
        case ANCHOR_TOP_LEFT: x = mn.x;
            y = mn.y;
            break;
        case ANCHOR_TOP_CENTER: x = cx;
            y = mn.y;
            break;
        case ANCHOR_TOP_RIGHT: x = mx.x;
            y = mn.y;
            break;
        case ANCHOR_CENTER_LEFT: x = mn.x;
            y = cy;
            break;
        case ANCHOR_CENTER: x = cx;
            y = cy;
            break;
        case ANCHOR_CENTER_RIGHT: x = mx.x;
            y = cy;
            break;
        case ANCHOR_BOTTOM_LEFT: x = mn.x;
            y = mx.y;
            break;
        case ANCHOR_BOTTOM_CENTER: x = cx;
            y = mx.y;
            break;
        case ANCHOR_BOTTOM_RIGHT: x = mx.x;
            y = mx.y;
            break;
    }
    return ImVec2(x, y);
}

// Scales the configured reveal radius by the current zoom so the revealed region covers a constant
// amount of template space at any zoom (the radius setting is in template pixels, not screen pixels).
static float reveal_radius_screen_px(const AppSettings *settings, const Tracker *t) {
    return settings->checkbox_reveal_radius * t->zoom_level;
}

// Resolves the anchor used for a text reveal test: the element's configured anchor when it has a
// manual position, otherwise the fallback that matches its auto-layout draw (centred or inline).
static AnchorPoint reveal_anchor(const AppSettings *settings, const ManualPos &pos, AnchorPoint fallback) {
    return (settings->use_manual_layout && pos.is_set) ? pos.anchor : fallback;
}

// Combined on-screen + cursor-reveal test for text draws. When "Also Reveal Text Near Cursor" is on
// (and not visual-editing), item text only renders within the reveal radius of the cursor, measured
// from the text's anchor point so it reveals in step with where the element is placed.
static bool text_reveal_ok(const ImVec2 &mn, const ImVec2 &mx, AnchorPoint anchor,
                           const ImVec2 &display_size, const AppSettings *settings, const Tracker *t) {
    return rect_on_screen(mn, mx, display_size) &&
           point_in_reveal_radius(rect_anchor_point(mn, mx, anchor),
                                  settings->text_reveal_enabled && !t->is_visual_layout_editing,
                                  reveal_radius_screen_px(settings, t));
}

// Returns CalcTextSize(name).x for the given font size, cached on the caller's fields. Display
// names are immutable, so the width is only re-measured when the font size changes (the auto-layout
// width pre-pass would otherwise measure every item every frame).
static float tracker_cached_name_width(const char *name, float &cache_w, float &cache_font,
                                       float font_size, float base_size) {
    if (cache_font != font_size) {
        ImGui::SetWindowFontScale(base_size > 0.0f ? (font_size / base_size) : 1.0f);
        cache_w = ImGui::CalcTextSize(name).x;
        ImGui::SetWindowFontScale(1.0f);
        cache_font = font_size;
    }
    return cache_w;
}

// Like tracker_cached_name_width but for text that changes at runtime (progress/stage strings).
// Re-measured only when the text content or the font size changes.
static float tracker_cached_text_width(const char *text, char *cache_text, int cache_text_size,
                                       float &cache_w, float &cache_font, float font_size, float base_size) {
    if (cache_font != font_size || strcmp(text, cache_text) != 0) {
        ImGui::SetWindowFontScale(base_size > 0.0f ? (font_size / base_size) : 1.0f);
        cache_w = ImGui::CalcTextSize(text).x;
        ImGui::SetWindowFontScale(1.0f);
        cache_font = font_size;
        strncpy(cache_text, text, (size_t) cache_text_size - 1);
        cache_text[cache_text_size - 1] = '\0';
    }
    return cache_w;
}

bool tracker_get_current_element_pos(Tracker *t, const char *section, const char *root_name,
                                     const char *parent_root_name, const char *element,
                                     AnchorPoint anchor, float *out_x, float *out_y) {
    if (!t || !t->template_data || !section || !root_name || !element || !out_x || !out_y) return false;
    TemplateData *td = t->template_data;
    bool has_parent = parent_root_name && parent_root_name[0] != '\0';

    auto pick = [&](ManualPos *icon, ManualPos *text, ManualPos *prog) -> ManualPos *{
        if (strcmp(element, "icon") == 0) return icon;
        if (strcmp(element, "text") == 0) return text;
        if (strcmp(element, "progress") == 0) return prog;
        return nullptr;
    };

    auto find_in_categories = [&](TrackableCategory **arr, int count) -> ManualPos *{
        const char *wanted = has_parent ? parent_root_name : root_name;
        for (int i = 0; i < count; i++) {
            TrackableCategory *cat = arr[i];
            if (!cat || strcmp(cat->root_name, wanted) != 0) continue;
            if (!has_parent) return pick(&cat->icon_pos, &cat->text_pos, &cat->progress_pos);
            for (int j = 0; j < cat->criteria_count; j++) {
                TrackableItem *crit = cat->criteria[j];
                if (crit && strcmp(crit->root_name, root_name) == 0)
                    return pick(&crit->icon_pos, &crit->text_pos, &crit->progress_pos);
            }
            return nullptr;
        }
        return nullptr;
    };

    auto find_in_items = [&](TrackableItem **arr, int count) -> ManualPos *{
        for (int i = 0; i < count; i++) {
            if (arr[i] && strcmp(arr[i]->root_name, root_name) == 0)
                return pick(&arr[i]->icon_pos, &arr[i]->text_pos, &arr[i]->progress_pos);
        }
        return nullptr;
    };

    ManualPos *pos = nullptr;
    if (strcmp(section, "advancement") == 0) {
        pos = find_in_categories(td->advancements, td->advancement_count);
    } else if (strcmp(section, "stat") == 0) {
        pos = find_in_categories(td->stats, td->stat_count);
    } else if (strcmp(section, "unlock") == 0) {
        pos = find_in_items(td->unlocks, td->unlock_count);
    } else if (strcmp(section, "custom") == 0) {
        pos = find_in_items(td->custom_goals, td->custom_goal_count);
    } else if (strcmp(section, "multi_stage") == 0) {
        for (int i = 0; i < td->multi_stage_goal_count && !pos; i++) {
            MultiStageGoal *goal = td->multi_stage_goals[i];
            if (goal && strcmp(goal->root_name, root_name) == 0)
                pos = pick(&goal->icon_pos, &goal->text_pos, &goal->progress_pos);
        }
    } else if (strcmp(section, "counter") == 0) {
        for (int i = 0; i < td->counter_goal_count && !pos; i++) {
            CounterGoal *goal = td->counter_goals[i];
            if (goal && strcmp(goal->root_name, root_name) == 0)
                pos = pick(&goal->icon_pos, &goal->text_pos, &goal->progress_pos);
        }
    }

    if (!pos || !pos->auto_valid) return false;

    ImVec2 anchor_off = get_anchor_offset(anchor, pos->auto_w, pos->auto_h);
    *out_x = fminf(fmaxf(roundf(pos->auto_x - anchor_off.x), -MANUAL_POS_MAX), MANUAL_POS_MAX);
    *out_y = fminf(fmaxf(roundf(pos->auto_y - anchor_off.y), -MANUAL_POS_MAX), MANUAL_POS_MAX);
    return true;
}

bool tracker_get_view_center_world(const Tracker *t, float *out_x, float *out_y) {
    if (!t || !out_x || !out_y || t->zoom_level <= 0.0f) return false;
    ImVec2 display_size = ImGui::GetIO().DisplaySize;
    if (display_size.x <= 0.0f || display_size.y <= 0.0f) return false;

    float center_x = (display_size.x * 0.5f - t->camera_offset.x) / t->zoom_level;
    float center_y = (display_size.y * 0.5f - t->camera_offset.y) / t->zoom_level;
    *out_x = fminf(fmaxf(roundf(center_x), -MANUAL_POS_MAX), MANUAL_POS_MAX);
    *out_y = fminf(fmaxf(roundf(center_y), -MANUAL_POS_MAX), MANUAL_POS_MAX);
    return true;
}

// Initializes an unset ManualPos by reverse-engineering its world position from the registered screen rect.
static void init_unset_pos_from_screen(ManualPos *pos, float zoom_level, ImVec2 camera_offset) {
    if (pos->is_set) return;
    // Search the previous frame's registration list (complete), since the current frame's
    // list may be incomplete during rendering when items are registered incrementally.
    for (const auto &item: s_visual_layout_items_prev) {
        if (item.pos == pos) {
            pos->is_set = true;
            float world_top_left_x = (item.screen_pos.x - camera_offset.x) / zoom_level;
            float world_top_left_y = (item.screen_pos.y - camera_offset.y) / zoom_level;
            float element_w = item.size.x / zoom_level;
            float element_h = item.size.y / zoom_level;
            ImVec2 anchor_off = get_anchor_offset(pos->anchor, element_w, element_h);
            pos->x = roundf(world_top_left_x - anchor_off.x);
            pos->y = roundf(world_top_left_y - anchor_off.y);
            return;
        }
    }
    // Fallback if not found (shouldn't happen)
    pos->is_set = true;
    pos->x = 100.0f;
    pos->y = 100.0f;
}

// Records the world-space rect an element occupies, so the template editor can seed manual
// coordinates with the spot the element currently has. Elements that are drawn get this from their
// drag handle; hidden ones have to record it themselves, which is only worth doing while the
// template editor is open (tracker_layout_capture_active()).
static void record_auto_layout_rect(const Tracker *t, ManualPos &pos, ImVec2 screen_pos, ImVec2 size) {
    pos.auto_x = (screen_pos.x - t->camera_offset.x) / t->zoom_level;
    pos.auto_y = (screen_pos.y - t->camera_offset.y) / t->zoom_level;
    pos.auto_w = size.x / t->zoom_level;
    pos.auto_h = size.y / t->zoom_level;
    pos.auto_valid = true;
}

// True while the template editor is open, where positions of hidden elements are worth measuring.
// Everywhere else, hidden elements stay as cheap as they have always been.
static inline bool tracker_layout_capture_active(const Tracker *t) {
    return t->temp_creator_window_open;
}

// A goal name that is empty, or hidden in the manual layout, takes no line (or spot), so the progress
// text flowing after it moves into its place.
static inline bool tracker_name_takes_line(const char *display_name, bool hidden_in_layout) {
    return display_name[0] != '\0' && !hidden_in_layout;
}

static inline float tracker_name_line_advance(bool name_takes_line, float text_h, float zoom) {
    return name_takes_line ? (text_h + 4.0f) * zoom : 0.0f;
}

// A name that takes no line has no drag handle and hands its automatic spot to the progress text
// flowing from it, even when the name has coordinates of its own, so that progress hangs off the icon.
static ManualPos *tracker_progress_hierarchy_parent(bool name_takes_line, ManualPos &icon_pos,
                                                    ManualPos &text_pos) {
    return name_takes_line ? &text_pos : &icon_pos;
}

// Draws a contrasting crosshair (black outline + white inner) at the given screen position.
static void draw_anchor_crosshair(ImDrawList *draw_list, ImVec2 pos, float size) {
    ImU32 outline_color = IM_COL32(0, 0, 0, 200);
    ImU32 inner_color = IM_COL32(255, 255, 255, 220);
    float half = size * 0.5f;

    // Horizontal line - black outline then white inner
    draw_list->AddLine(ImVec2(pos.x - half, pos.y), ImVec2(pos.x + half, pos.y), outline_color, 3.0f);
    draw_list->AddLine(ImVec2(pos.x - half, pos.y), ImVec2(pos.x + half, pos.y), inner_color, 1.0f);

    // Vertical line - black outline then white inner
    draw_list->AddLine(ImVec2(pos.x, pos.y - half), ImVec2(pos.x, pos.y + half), outline_color, 3.0f);
    draw_list->AddLine(ImVec2(pos.x, pos.y - half), ImVec2(pos.x, pos.y + half), inner_color, 1.0f);
}

// Computes the screen position of the anchor point within an element's bounding box.
// item_screen_pos is the top-left of the rendered element, hit_box_size is in screen pixels.
static ImVec2 get_anchor_screen_pos(AnchorPoint anchor, ImVec2 item_screen_pos, ImVec2 hit_box_size) {
    float ax = 0.0f, ay = 0.0f; // Fractional position within the bounding box
    switch (anchor) {
        case ANCHOR_TOP_LEFT: ax = 0.0f;
            ay = 0.0f;
            break;
        case ANCHOR_TOP_CENTER: ax = 0.5f;
            ay = 0.0f;
            break;
        case ANCHOR_TOP_RIGHT: ax = 1.0f;
            ay = 0.0f;
            break;
        case ANCHOR_CENTER_LEFT: ax = 0.0f;
            ay = 0.5f;
            break;
        case ANCHOR_CENTER: ax = 0.5f;
            ay = 0.5f;
            break;
        case ANCHOR_CENTER_RIGHT: ax = 1.0f;
            ay = 0.5f;
            break;
        case ANCHOR_BOTTOM_LEFT: ax = 0.0f;
            ay = 1.0f;
            break;
        case ANCHOR_BOTTOM_CENTER: ax = 0.5f;
            ay = 1.0f;
            break;
        case ANCHOR_BOTTOM_RIGHT: ax = 1.0f;
            ay = 1.0f;
            break;
    }
    return ImVec2(item_screen_pos.x + hit_box_size.x * ax, item_screen_pos.y + hit_box_size.y * ay);
}

/**
 * @brief Points the template editor at the goal an element on the map belongs to.
 *
 * Criteria and sub-stats hand over their parent, since that is what the editor's list selects, with
 * the child kept alongside so the editor can scroll to it inside the parent.
 */
static void visual_set_editor_target(Tracker *t, const char *goal_type, const char *root_name,
                                     const char *parent_root_name) {
    if (!t || !goal_type) return;

    if (parent_root_name && parent_root_name[0] != '\0') {
        strncpy(t->visual_drag_root_name, parent_root_name, sizeof(t->visual_drag_root_name) - 1);
        t->visual_drag_root_name[sizeof(t->visual_drag_root_name) - 1] = '\0';
        if (root_name && root_name[0] != '\0') {
            strncpy(t->visual_drag_child_root_name, root_name, sizeof(t->visual_drag_child_root_name) - 1);
            t->visual_drag_child_root_name[sizeof(t->visual_drag_child_root_name) - 1] = '\0';
        } else {
            t->visual_drag_child_root_name[0] = '\0';
        }
        if (strcmp(goal_type, "Sub-Stat") == 0) {
            strncpy(t->visual_drag_goal_type, "Stat", sizeof(t->visual_drag_goal_type) - 1);
        } else if (strcmp(goal_type, "Achievement") == 0) {
            strncpy(t->visual_drag_goal_type, "Achievement", sizeof(t->visual_drag_goal_type) - 1);
        } else {
            strncpy(t->visual_drag_goal_type, "Advancement", sizeof(t->visual_drag_goal_type) - 1);
        }
        t->visual_drag_goal_type[sizeof(t->visual_drag_goal_type) - 1] = '\0';
    } else if (root_name && root_name[0] != '\0') {
        strncpy(t->visual_drag_root_name, root_name, sizeof(t->visual_drag_root_name) - 1);
        t->visual_drag_root_name[sizeof(t->visual_drag_root_name) - 1] = '\0';
        strncpy(t->visual_drag_goal_type, goal_type, sizeof(t->visual_drag_goal_type) - 1);
        t->visual_drag_goal_type[sizeof(t->visual_drag_goal_type) - 1] = '\0';
        t->visual_drag_child_root_name[0] = '\0';
    }
}

// Helper function to handle Visual Layout Drag-and-Drop editing
static void handle_visual_layout_dragging(Tracker *t, const char *id, ImVec2 item_screen_pos, ImVec2 hit_box_size,
                                          ManualPos &target_pos, const char *goal_type,
                                          const char *display_name, const char *element_type,
                                          const char *root_name = nullptr,
                                          const char *parent_display_name = nullptr,
                                          const char *parent_root_name = nullptr,
                                          ManualPos *hierarchy_parent_pos = nullptr,
                                          const char *goal_type_label = nullptr) {
    // Remember where this element actually rendered, so the template editor can seed manual
    // coordinates with the position the element currently has instead of a fixed default.
    record_auto_layout_rect(t, target_pos, item_screen_pos, hit_box_size);

    if (!t->is_visual_layout_editing) return;

    ImGui::PushID(id);
    // Create an invisible button over the item so ImGui captures the mouse.
    // ImGuiItemFlags_NoNav keeps keyboard navigation off the handle: the movement hotkeys are
    // arrow keys by default, and a nav move would park the nav cursor on some unrelated handle,
    // which then counts as hovered and shows its tooltip in place of the one under the mouse.
    ImGui::SetCursorScreenPos(item_screen_pos);
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    ImGui::InvisibleButton("##drag_handle", hit_box_size);
    ImGui::PopItemFlag();

    bool is_dragging = ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left);
    bool is_hovered = ImGui::IsItemHovered();
    bool is_just_clicked = ImGui::IsItemActivated();

    // Build this item's linkable-goal identity so a visual selection can be appended as
    // linked goals in the template editor. Mirrors the section/type mapping used there.
    CounterLinkedGoal link = {};
    bool linkable = true;
    if (strcmp(goal_type, "Stat") == 0 || strcmp(goal_type, "Sub-Stat") == 0) {
        link.type = LINK_TYPE_STAT;
    } else if (strcmp(goal_type, "Advancement") == 0 || strcmp(goal_type, "Achievement") == 0 ||
               strcmp(goal_type, "Criterion") == 0) {
        link.type = LINK_TYPE_ADVANCEMENT;
    } else if (strcmp(goal_type, "Unlock") == 0) {
        link.type = LINK_TYPE_UNLOCK;
    } else if (strcmp(goal_type, "Custom Goal") == 0) {
        link.type = LINK_TYPE_CUSTOM;
    } else if (strcmp(goal_type, "Multi-Stage Goal") == 0) {
        link.type = LINK_TYPE_MULTI_STAGE;
    } else if (strcmp(goal_type, "Counter") == 0) {
        link.type = LINK_TYPE_COUNTER;
    } else {
        linkable = false;
    }
    // Decorations are no linked-goal targets, but the delete and copy hotkeys still act on them,
    // so their id is carried in the same field.
    bool is_decoration = (strcmp(goal_type, "Decoration") == 0);
    if ((linkable || is_decoration) && root_name && root_name[0] != '\0') {
        strncpy(link.root_name, root_name, sizeof(link.root_name) - 1);
        if (parent_root_name && parent_root_name[0] != '\0') {
            strncpy(link.parent_root, parent_root_name, sizeof(link.parent_root) - 1);
        }
    } else {
        linkable = false;
        is_decoration = false;
    }

    // Stable identity for this draggable element, used to restore the selection across a template
    // reload. The four parts uniquely identify each handle (e.g. an advancement's Icon vs Text, or a
    // decoration's Endpoint 1 vs Bend 2). \x1f is a non-printable separator that can't appear in names.
    // The key is only ever read for selected items (captured just before a reload) and the single
    // post-reload frame that rematches every item, so only build it in those cases. Building this
    // 512-byte string for every handle every frame was needless per-frame work while layout editing.
    char visual_item_key[512];
    bool identify_item = (s_visual_remap_after_reload || is_just_clicked ||
                          s_visual_selected_items.count(&target_pos) > 0);
    if (identify_item) {
        snprintf(visual_item_key, sizeof(visual_item_key), "%s\x1f%s\x1f%s\x1f%s",
                 goal_type ? goal_type : "",
                 parent_root_name ? parent_root_name : "",
                 root_name ? root_name : "",
                 element_type ? element_type : "");
    } else {
        visual_item_key[0] = '\0';
    }

    // Register this item for selection rectangle hit-testing
    s_visual_layout_items.push_back({
        item_screen_pos, hit_box_size, &target_pos, link, linkable,
        visual_item_key,
        identify_item && element_type ? element_type : "",
        is_decoration
    });

    // Record this element's hierarchical parent so multi-drag can leave automatic children alone.
    s_visual_parent_map[&target_pos] = hierarchy_parent_pos;

    // Mark that an item was interacted with (prevents selection rectangle from starting)
    if (is_hovered || ImGui::IsItemActive()) {
        t->visual_item_interacted_this_frame = true;
    }

    // Handle click-to-select/deselect
    if (is_just_clicked) {
        ImGuiIO &click_io = ImGui::GetIO();
        bool ctrl_held = click_io.KeyCtrl; // Ctrl on Windows/Linux, Cmd on macOS
        bool is_selected = s_visual_selected_items.count(&target_pos) > 0;
        t->visual_deselect_candidate = nullptr;
        if (ctrl_held) {
            // Ctrl+Click: toggle this item in the selection
            if (is_selected) {
                s_visual_selected_items.erase(&target_pos);
            } else {
                s_visual_selected_items.insert(&target_pos);
            }
        } else if (!is_selected) {
            // Normal click on unselected item: clear selection, select only this one
            s_visual_selected_items.clear();
            s_visual_selected_items.insert(&target_pos);
        } else {
            // Already selected (without Ctrl): keep the selection for now (allows multi-drag).
            // A plain click (no drag) on release will deselect it again.
            t->visual_deselect_candidate = &target_pos;
        }

        // Signal the editor to select this goal (without opening Layout Coordinates)
        visual_set_editor_target(t, goal_type, root_name, parent_root_name);
        t->visual_layout_just_clicked = true;
    }

    // Right-clicking an element shows it in the template editor without touching the map selection,
    // so a group stays selected while single goals are inspected. Right-dragging pans the map, so
    // only a press that never turned into a drag counts as a click here.
    if (is_hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
        !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Right)) {
        visual_set_editor_target(t, goal_type, root_name, parent_root_name);
        t->visual_layout_just_clicked = true;
    }

    // A plain click (press + release without dragging) on an already-selected item deselects it.
    if (ImGui::IsItemDeactivated()) {
        if (t->visual_deselect_candidate == &target_pos &&
            !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left)) {
            s_visual_selected_items.erase(&target_pos);
        }
        t->visual_deselect_candidate = nullptr;
    }

    if (is_dragging) {
        ImGuiIO &io = ImGui::GetIO();

        // Communicate the dragged goal's identity to the template editor
        // For criteria/sub-stats, select the parent goal instead
        visual_set_editor_target(t, goal_type, root_name, parent_root_name);

        // If this is the very first time dragging it, reverse-engineer its current
        // procedural screen position back into World X/Y coordinates!
        if (!target_pos.is_set) {
            target_pos.is_set = true;
            float world_top_left_x = (item_screen_pos.x - t->camera_offset.x) / t->zoom_level;
            float world_top_left_y = (item_screen_pos.y - t->camera_offset.y) / t->zoom_level;
            float element_w = hit_box_size.x / t->zoom_level;
            float element_h = hit_box_size.y / t->zoom_level;
            ImVec2 anchor_off = get_anchor_offset(target_pos.anchor, element_w, element_h);
            target_pos.x = roundf(world_top_left_x - anchor_off.x);
            target_pos.y = roundf(world_top_left_y - anchor_off.y);
        }

        float dx = io.MouseDelta.x / t->zoom_level;
        float dy = io.MouseDelta.y / t->zoom_level;

        // Apply drag delta to this item
        target_pos.x = fminf(fmaxf(roundf(target_pos.x + dx), -MANUAL_POS_MAX), MANUAL_POS_MAX);
        target_pos.y = fminf(fmaxf(roundf(target_pos.y + dy), -MANUAL_POS_MAX), MANUAL_POS_MAX);

        // Multi-drag: also move all OTHER selected items by the same delta
        if (s_visual_selected_items.count(&target_pos) > 0) {
            for (ManualPos *sel_pos: s_visual_selected_items) {
                if (sel_pos == &target_pos) continue;
                // Leave a still-automatic child automatic when one of its ancestors is also part
                // of the selection: the child follows the parent procedurally, so it must not be
                // stamped with explicit coordinates. Children that are already manually placed
                // still move, to keep the whole group together.
                if (!sel_pos->is_set && visual_pos_has_selected_ancestor(sel_pos)) continue;
                init_unset_pos_from_screen(sel_pos, t->zoom_level, t->camera_offset);
                sel_pos->x = fminf(fmaxf(roundf(sel_pos->x + dx), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                sel_pos->y = fminf(fmaxf(roundf(sel_pos->y + dy), -MANUAL_POS_MAX), MANUAL_POS_MAX);
            }
        }

        // Signal the Editor to sync this frame!
        t->visual_layout_just_dragged = true;
        t->visual_autopan_drag_pos = &target_pos;
        SDL_SetAtomicInt(&g_templates_changed, 1);
    }

    // Draw anchor crosshair when dragging or hovering
    if (is_dragging || is_hovered) {
        ImDrawList *draw_list = ImGui::GetForegroundDrawList();
        ImVec2 anchor_screen = get_anchor_screen_pos(target_pos.anchor, item_screen_pos, hit_box_size);
        float crosshair_size = 12.0f;
        draw_anchor_crosshair(draw_list, anchor_screen, crosshair_size);
    }

    // Show tooltip on hover or while dragging
    if (is_hovered || is_dragging) {
        if (is_hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        const char *shown_type = goal_type_label ? goal_type_label : goal_type;
        char tooltip[512];
        if (is_dragging) {
            if (parent_display_name) {
                snprintf(tooltip, sizeof(tooltip),
                         "%s: \"%s\" - %s\nPart of \"%s\"\n\n"
                         "X: %.0f   Y: %.0f",
                         shown_type, display_name, element_type, parent_display_name,
                         target_pos.x, target_pos.y);
            } else {
                snprintf(tooltip, sizeof(tooltip),
                         "%s: \"%s\" - %s\n\n"
                         "X: %.0f   Y: %.0f",
                         shown_type, display_name, element_type,
                         target_pos.x, target_pos.y);
            }
        } else {
            float display_x, display_y;
            if (target_pos.is_set) {
                display_x = target_pos.x;
                display_y = target_pos.y;
            } else {
                float world_top_left_x = (item_screen_pos.x - t->camera_offset.x) / t->zoom_level;
                float world_top_left_y = (item_screen_pos.y - t->camera_offset.y) / t->zoom_level;
                float element_w = hit_box_size.x / t->zoom_level;
                float element_h = hit_box_size.y / t->zoom_level;
                ImVec2 anchor_off = get_anchor_offset(target_pos.anchor, element_w, element_h);
                display_x = roundf(world_top_left_x - anchor_off.x);
                display_y = roundf(world_top_left_y - anchor_off.y);
            }
            if (parent_display_name) {
                snprintf(tooltip, sizeof(tooltip),
                         "%s: \"%s\" - %s\nPart of \"%s\"\n\n"
                         "X: %.0f   Y: %.0f\n"
                         "Drag to reposition.\n"
                         "The keys in Settings > Hotkeys move the selection by 1 or 10 pixels.",
                         shown_type, display_name, element_type, parent_display_name,
                         display_x, display_y);
            } else {
                snprintf(tooltip, sizeof(tooltip),
                         "%s: \"%s\" - %s\n\n"
                         "X: %.0f   Y: %.0f\n"
                         "Drag to reposition.\n"
                         "The keys in Settings > Hotkeys move the selection by 1 or 10 pixels.",
                         shown_type, display_name, element_type,
                         display_x, display_y);
            }
        }
        ImGui::SetTooltip("%s", tooltip);
    }
    ImGui::PopID();
}

/**
 * @brief Decides whether an item should be hidden purely from the hiding mode + template/completion state.
 *
 * Centralizes the per-mode logic so the "Invert Hiding Mode" setting can flip the completion test in one place.
 * When inverted, "Hide All Completed" hides items that are NOT yet completed instead of the completed ones.
 *
 * @param settings The app settings.
 * @param is_template_hidden True if the item is marked "Hidden" in the template.
 * @param is_done True if the item is considered completed.
 */
static inline bool tracker_should_hide_by_mode(const AppSettings *settings, bool is_template_hidden, bool is_done) {
    bool template_hidden = !settings->use_manual_layout && is_template_hidden;
    switch (settings->goal_hiding_mode) {
        case HIDE_ALL_COMPLETED:
            return template_hidden || (settings->invert_hiding_mode ? !is_done : is_done);
        case HIDE_ONLY_TEMPLATE_HIDDEN:
            return template_hidden;
        case SHOW_ONLY_INCOMPLETE:
            // Completion is the only criterion here: template-hidden items still show while incomplete.
            // Inverted, it keeps only the completed items visible instead.
            return settings->invert_hiding_mode ? !is_done : is_done;
        case SHOW_ALL:
        default:
            return false;
    }
}

/**
 * @brief Hiding test for a criterion / sub-stat: the hiding mode, plus grouped criteria that are
 * represented by the first member of their group (see TrackableItem::hidden_by_group).
 */
static inline bool tracker_should_hide_criterion(const AppSettings *settings, const TrackableItem *crit) {
    return crit->hidden_by_group || tracker_should_hide_by_mode(settings, crit->is_hidden, crit->done);
}

/**
 * @brief Decides whether an element marked "Hidden" in the Visual Layout Editor stays hidden.
 *
 * Manual layout has its own per-element hidden flag, which is the manual-layout counterpart of the
 * template "Hidden" flag. It applies in every mode except "Show All", and in "Show Only Incomplete"
 * it only applies to the side the mode filters out, so hidden elements on the shown side are revealed
 * there too.
 *
 * @param settings The app settings.
 * @param is_done True if the item is considered completed.
 */
static inline bool tracker_layout_hiding_active(const AppSettings *settings, bool is_done) {
    switch (settings->goal_hiding_mode) {
        case SHOW_ALL:
            return false;
        case SHOW_ONLY_INCOMPLETE:
            return settings->invert_hiding_mode ? !is_done : is_done;
        default:
            return true;
    }
}

static bool tracker_sub_item_fully_hidden_in_layout(const AppSettings *settings, const TrackableItem *crit,
                                                    bool is_stat_section, bool parent_fully_hidden_in_layout) {
    if (!settings->use_manual_layout) return false;
    bool hiding_active = tracker_layout_hiding_active(settings, crit->done);
    auto hidden = [&](const ManualPos &pos) {
        return (pos.is_hidden_in_layout && hiding_active) || (!pos.is_set && parent_fully_hidden_in_layout);
    };
    bool has_progress = is_stat_section && ((crit->goal > 0 && !item_progress_hidden(crit)) || crit->goal == -1);
    return hidden(crit->icon_pos) && hidden(crit->text_pos) && (!has_progress || hidden(crit->progress_pos));
}

/**
 * @brief Decides whether an item should be drawn faded (greyed out / lower transparency).
 *
 * Normally completed items are faded. With "Invert Hiding Mode" enabled the fade applies to
 * incomplete items instead, so completed goals pop to full transparency.
 *
 * @param settings The app settings.
 * @param is_done True if the item is considered completed.
 */
static inline bool tracker_is_faded_by_mode(const AppSettings *settings, bool is_done) {
    return settings->invert_hiding_mode ? !is_done : is_done;
}

// Opacity of elements the Visual Layout Editor shows although they are hidden outside of it, the same
// fade completed goals get.
static const float VLE_HIDDEN_ELEMENT_ALPHA = ADVANCELY_FADED_ALPHA / 255.0f;

/**
 * @brief Decides whether an element is drawn see-through in the Visual Layout Editor.
 *
 * The editor shows everything, so an element its manual layout "Hide" checkbox would hide is faded
 * instead. The goal's "Hidden" checkbox only hides goals in the automatic layout, so it plays no part.
 *
 * @param pos The element's manual position.
 */
static inline bool tracker_vle_fades_element(const Tracker *t, const ManualPos &pos) {
    return t->is_visual_layout_editing && pos.is_hidden_in_layout;
}

// Scales the opacity of every vertex added to the draw list since vtx_start, so whatever was drawn in
// between (images, text, checkboxes) becomes see-through as a whole.
static void tracker_fade_vertices_since(ImDrawList *draw_list, int vtx_start, float alpha) {
    for (int i = vtx_start; i < draw_list->VtxBuffer.Size; i++) {
        ImU32 &col = draw_list->VtxBuffer[i].col;
        ImU32 a = (col & IM_COL32_A_MASK) >> IM_COL32_A_SHIFT;
        col = (col & ~IM_COL32_A_MASK) | ((ImU32) ((float) a * alpha) << IM_COL32_A_SHIFT);
    }
}

/**
 * @brief Helper to draw a separator line with a title and completion counters for a new section.
 *
 * @param t The tracker instance.
 * @param settings The app settings.
 * @param current_y The current y position in the world.
 * @param title The title of the section.
 * @param text_color The text color for the title.
 * @param completed_count Number of completed main items in this section (respecting hiding mode), or -1 to
 * show only how many there are.
 * @param total_visible_count Total number of main items considered for this section (respecting hiding mode).
 * @param completed_sub_count Number of completed sub-items (criteria/sub-stats/stages) (use -1 if not applicable).
 * @param total_visible_sub_count Total number of sub-items considered (use -1 if not applicable).
 */
static void render_section_separator(Tracker *t, const AppSettings *settings, float &current_y, const char *title,
                                     ImU32 text_color, int completed_count, int total_visible_count,
                                     int completed_sub_count, int total_visible_sub_count) {
    ImGuiIO &io = ImGui::GetIO();
    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    float zoom = t->zoom_level;
    float scale_factor;

    current_y += 12.0f; // Padding before the separator

    // Construct counter string based on hiding mode
    char counter_str[128] = "";
    if (total_visible_count > 0 && completed_count < 0) {
        // Sections whose goals never complete (post-run statistics) only show how many there are
        snprintf(counter_str, sizeof(counter_str), "  (%d)", total_visible_count);
    } else if (total_visible_count > 0) {
        // Only show counters if there are items to count
        if (settings->goal_hiding_mode == HIDE_ALL_COMPLETED ||
            settings->goal_hiding_mode == SHOW_ONLY_INCOMPLETE) {
            // --- HIDE_ALL_COMPLETED / SHOW_ONLY_INCOMPLETE Mode: Show only totals ---
            if (completed_sub_count != -1 && total_visible_sub_count > 0) {
                // Sections with sub-items (Advancements/Stats with criteria, Multi-Stage)
                // Format: "Title (Total Main | Total Sub)"
                snprintf(counter_str, sizeof(counter_str), "  (%d  -  %d)",
                         total_visible_count, total_visible_sub_count);
            } else {
                // Sections without sub-items (Unlocks, Custom Goals, simple Adv/Stats)
                // Format: "Title (Total Main)"
                snprintf(counter_str, sizeof(counter_str), "  (%d)",
                         total_visible_count);
            }
        } else {
            // --- HIDE_ONLY_TEMPLATE_HIDDEN or SHOW_ALL Mode: Show completed/total ---
            if (completed_sub_count != -1 && total_visible_sub_count > 0) {
                // Sections with sub-items
                // Format: "Title (Completed Main / Total Main | Completed Sub / Total Sub)"
                snprintf(counter_str, sizeof(counter_str), "  (%d/%d  -  %d/%d)",
                         completed_count, total_visible_count,
                         completed_sub_count, total_visible_sub_count);
            } else {
                // Sections without sub-items
                // Format: "Title (Completed Main / Total Main)"
                snprintf(counter_str, sizeof(counter_str), "  (%d/%d)",
                         completed_count, total_visible_count);
            }
        }
    }


    // Combine title and counter string
    char full_title[512];
    snprintf(full_title, sizeof(full_title), "%s%s", title, counter_str);

    // Use the tracker font size from settings for the separator title
    float main_text_size = settings->tracker_font_size;

    // Measure the combined text
    SET_FONT_SCALE(main_text_size, t->tracker_font->LegacySize);
    ImVec2 full_text_size = ImGui::CalcTextSize(full_title);
    RESET_FONT_SCALE();

    float screen_width_in_world = io.DisplaySize.x / zoom;

    // Center text in screen space (ignore camera_offset.x so it doesn't shift with the world)
    float text_pos_x_in_world = (screen_width_in_world - full_text_size.x) / 2.0f;
    ImVec2 final_text_pos = ImVec2(text_pos_x_in_world * zoom,
                                   current_y * zoom + t->camera_offset.y);

    draw_list->AddText(nullptr, main_text_size * zoom, final_text_pos, text_color, full_title);

    // Draw a shorter, centered line (40% of the visible width)
    float line_width_in_world = screen_width_in_world * TRACKER_SEPARATOR_LINE_WIDTH;
    float line_start_x_in_world = (screen_width_in_world - line_width_in_world) / 2.0f;
    float line_end_x_in_world = line_start_x_in_world + line_width_in_world;

    // Calculate line Y position based on the dynamic text size
    float line_y_offset = main_text_size + 14.0f; // TODO: Adjust vertical spacing here, 30 total rn
    ImVec2 line_start = ImVec2(line_start_x_in_world * zoom,
                               (current_y + line_y_offset) * zoom + t->camera_offset.y);
    ImVec2 line_end = ImVec2(line_end_x_in_world * zoom,
                             (current_y + line_y_offset) * zoom + t->camera_offset.y);

    draw_list->AddLine(line_start, line_end,
                       IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                ADVANCELY_FADED_ALPHA), 1.0f * zoom);

    // Adjust padding after separator based on dynamic text size
    current_y += line_y_offset + 20.0f; // TODO: Adjust vertical spacing here, 50 total
}

// Helper to calculate the global safe starting X-coordinate for unplaced auto-layout items
// Shifting them to the right of all manually placed items that have coordinates within the template
// Helper to calculate the global safe starting X-coordinate for unplaced auto-layout items
static float get_global_safe_x(Tracker *t) {
    if (!t || !t->template_data) return 50.0f;

    float max_x = 0.0f;

    auto check_pos = [&](const ManualPos &pos, float assumed_width) {
        if (pos.is_set) {
            float right_edge = pos.x + assumed_width;
            if (right_edge > max_x) max_x = right_edge;
        }
    };

    auto check_item = [&](TrackableItem *item) {
        if (!item) return;
        check_pos(item->icon_pos, 120.0f);
        check_pos(item->text_pos, 180.0f);
        check_pos(item->progress_pos, 150.0f); // Custom goal progress, obv. not unlocks
    };

    TemplateData *td = t->template_data;
    for (int i = 0; i < td->advancement_count; i++) {
        if (td->advancements[i]) {
            TrackableCategory *cat = td->advancements[i];
            // If parent is placed, assume a much wider width if it has children!
            float baseline_width = (cat->criteria_count > 0) ? 300.0f : 120.0f;

            check_pos(cat->icon_pos, baseline_width);
            check_pos(cat->text_pos, 180.0f);
            check_pos(cat->progress_pos, 150.0f);
            for (int j = 0; j < cat->criteria_count; j++) {
                check_item(cat->criteria[j]);
            }
        }
    }
    for (int i = 0; i < td->stat_count; i++) {
        if (td->stats[i]) {
            TrackableCategory *cat = td->stats[i];
            float baseline_width = (cat->criteria_count > 0 && !cat->is_single_stat_category) ? 300.0f : 120.0f;

            check_pos(cat->icon_pos, baseline_width);
            check_pos(cat->text_pos, 180.0f);
            check_pos(cat->progress_pos, 150.0f);
            for (int j = 0; j < cat->criteria_count; j++) {
                check_item(cat->criteria[j]);
            }
        }
    }
    for (int i = 0; i < td->unlock_count; i++) check_item(td->unlocks[i]);
    for (int i = 0; i < td->custom_goal_count; i++) check_item(td->custom_goals[i]);
    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        if (td->multi_stage_goals[i]) {
            check_pos(td->multi_stage_goals[i]->icon_pos, 120.0f);
            check_pos(td->multi_stage_goals[i]->text_pos, 180.0f);
            check_pos(td->multi_stage_goals[i]->progress_pos, 150.0f);
        }
    }
    // Counters draw exactly like a multi-stage goal does: one icon, one name, one progress line.
    // Leaving them out here let a manually placed counter sit under the auto-layout block, because
    // nothing pushed that block past it.
    for (int i = 0; i < td->counter_goal_count; i++) {
        if (td->counter_goals[i]) {
            check_pos(td->counter_goals[i]->icon_pos, 120.0f);
            check_pos(td->counter_goals[i]->text_pos, 180.0f);
            check_pos(td->counter_goals[i]->progress_pos, 150.0f);
        }
    }
    for (int i = 0; i < td->decoration_count; i++) {
        if (td->decorations[i]) {
            DecorationElement *deco = td->decorations[i];
            if (deco->type == DECORATION_TEXT_HEADER) {
                check_pos(deco->pos, 200.0f);
            } else if (deco->type == DECORATION_LINE) {
                float line_margin = deco->thickness * 0.5f;
                check_pos(deco->pos, line_margin);
                check_pos(deco->pos2, line_margin);
            } else if (deco->type == DECORATION_ARROW) {
                float arrow_margin = deco->thickness * 0.5f;
                check_pos(deco->pos, arrow_margin);
                check_pos(deco->pos2, arrow_margin);
                for (int b = 0; b < deco->bend_count; b++) {
                    check_pos(deco->bends[b], arrow_margin);
                }
            }
        }
    }

    if (max_x > 0.0f) {
        return max_x + 50.0f; // Return absolute furthest point + 50px padding
    }
    return 50.0f;
}

/**
 * @brief Renders a section of items that are TrackableCategories (e.g., Advancements, Recipes, Stats).
 * This function handles the uniform grid layout and the two-pass rendering for simple vs. complex items.
 * It distinguishes between advancements and stats with the bool flag and manages all the checkbox logic,
 * communicating with the settings.json file. It also calculates and displays completion counters.
 *
 * Implements LOD (Level of Detail) to hide text and simplify icons when zoomed out.
 * @param t The tracker instance.
 * @param settings The app settings.
 * @param current_y The current y position in the world.
 * @param categories The array of TrackableCategory pointers.
 * @param count The number of TrackableCategory pointers in the array.
 * @param section_title The title of the section.
 * @param is_stat_section True if the section is for stats, false if it's for advancements.
 * @param version The game version (MC_Version).
 */
// Whether the post-run statistics are on the map at all. The Visual Layout Editor always shows them so
// they can be placed. Otherwise "Show All" (inverted or not) shows them throughout the run, the two
// hiding modes (inverted or not) once the run is completed, and "Show Only Incomplete/Completed" never.
static bool tracker_post_run_stats_shown(const Tracker *t, const AppSettings *settings) {
    if (t->is_visual_layout_editing) return true;
    switch (settings->goal_hiding_mode) {
        case SHOW_ALL:
            return true;
        case HIDE_ALL_COMPLETED:
        case HIDE_ONLY_TEMPLATE_HIDDEN:
            return t->template_data && t->template_data->run_completed;
        default:
            return false;
    }
}

static void render_trackable_category_section(Tracker *t, const AppSettings *app_settings, float &current_y,
                                              TrackableCategory **categories, int count, const char *section_title,
                                              bool is_stat_section, MC_Version version) {
    PROFILE_SCOPE(section_title);
    const bool is_post_run_section = is_stat_section && strcmp(section_title, "Post-Run Statistics") == 0;
    if (is_post_run_section && !tracker_post_run_stats_shown(t, app_settings)) return;

    // Once shown, post-run statistics are never faded or hidden for being incomplete: only the template
    // "Hidden" flag (and the manual layout's own hiding) still applies, the way "Hide Template-Hidden" does.
    const AppSettings *settings = app_settings;
    if (is_post_run_section) {
        static AppSettings s_post_run_settings;
        s_post_run_settings = *app_settings;
        if (s_post_run_settings.goal_hiding_mode != SHOW_ALL)
            s_post_run_settings.goal_hiding_mode = HIDE_ONLY_TEMPLATE_HIDDEN;
        s_post_run_settings.invert_hiding_mode = false;
        settings = &s_post_run_settings;
    }
    // --- LOD THRESHOLDS ---
    // 1. Zoom < 0.60: Hide Sub-Item Text & Progress Text
    const float LOD_TEXT_SUB_THRESHOLD = settings->lod_text_sub_threshold;
    // 2. Zoom < 0.40: Hide Main Item Text, Parent Checkboxes & Sub-Item Checkboxes
    const float LOD_TEXT_MAIN_THRESHOLD = settings->lod_text_main_threshold;
    // 3. Zoom < 0.25: Simplify Sub-Item Icons to Squares
    const float LOD_ICON_DETAIL_THRESHOLD = settings->lod_icon_detail_threshold;


    // --- Pre-computation and Filtering for Counters ---
    int total_visible_count = 0;
    int completed_count = 0;
    int total_visible_sub_count = 0;
    int completed_sub_count = 0;
    bool section_has_sub_items = false; // Flag if any category in this section has criteria/sub-stats

    for (int i = 0; i < count; ++i) {
        TrackableCategory *cat = categories[i];
        if (!cat) continue;

        // Skip hidden legacy stats entirely from counting
        if (is_stat_section && version <= MC_VERSION_1_6_4 && cat->criteria_count == 1 && cat->criteria[0]->goal == 0) {
            continue;
        }

        // Determine completion status for counting purposes
        bool is_category_considered_complete = false;
        if (is_stat_section) {
            is_category_considered_complete = cat->done;
        } else {
            is_category_considered_complete = (cat->criteria_count > 0) ? cat->all_template_criteria_met : cat->done;
        }

        // Determine if parent should be hidden based *only* on hiding mode + template hidden status
        bool should_hide_parent_based_on_mode = false;
        should_hide_parent_based_on_mode = tracker_should_hide_by_mode(settings, cat->is_hidden,
                                                                       is_category_considered_complete);

        // Skip entire category if hidden by mode
        if (should_hide_parent_based_on_mode) continue;

        // Apply Search Filter for counting
        bool parent_reveals_children = category_reveals_children(cat, t->search_buffer, is_stat_section, version);
        bool parent_matches_search = category_matches_search(cat, t->search_buffer, is_stat_section, version);
        bool parent_is_linked = s_linked_top.count(cat->root_name) > 0;
        bool any_visible_child_matches_search = false;
        bool any_child_is_linked = false;

        if (cat->criteria_count > 0 && !cat->is_single_stat_category) {
            // Only check children for complex types
            section_has_sub_items = true;
            for (int j = 0; j < cat->criteria_count; ++j) {
                TrackableItem *crit = cat->criteria[j];
                if (!crit) continue;

                // Determine if child should be hidden based *only* on hiding mode + template hidden status
                bool should_hide_child_based_on_mode = false;
                should_hide_child_based_on_mode = tracker_should_hide_criterion(settings, crit);

                if (should_hide_child_based_on_mode) continue; // Skip hidden child

                // Check if this child is linked via counter/header
                std::string link_key = std::string(cat->root_name) + "\t" + crit->root_name;
                bool child_linked = s_linked_sub.count(link_key) > 0;
                if (child_linked) any_child_is_linked = true;

                // Now check search filter for this visible child (criteria/sub-stats are Row 1)
                if (item_matches_search(crit, t->search_buffer, subitem_effective_row(cat))) {
                    any_visible_child_matches_search = true;
                    // Count this child towards sub-totals if it matches search
                    total_visible_sub_count++;
                    if (crit->done) {
                        completed_sub_count++;
                    }
                } else if (parent_reveals_children) {
                    // If parent matches, still count this visible (but non-matching) child towards sub-totals
                    total_visible_sub_count++;
                    if (crit->done) {
                        completed_sub_count++;
                    }
                } else if (child_linked) {
                    // Child is linked via counter/header search — count it
                    total_visible_sub_count++;
                    if (crit->done) {
                        completed_sub_count++;
                    }
                }
            }
        }

        // --- Count Main Item ---
        // Count if parent matches OR at least one visible child matches OR linked
        if (parent_matches_search || parent_is_linked || any_visible_child_matches_search || any_child_is_linked) {
            total_visible_count++;
            if (is_category_considered_complete) {
                completed_count++;
            }
        }
    }
    // --- End of Counter Calculation ---


    // --- Section Rendering ---

    // Check if *anything* should be rendered based on search + hiding (different from counting!)
    bool section_has_renderable_content = false;
    for (int i = 0; i < count; ++i) {
        TrackableCategory *cat = categories[i];
        if (!cat) continue;

        // Skip hidden legacy stats for rendering too
        if (is_stat_section && version <= MC_VERSION_1_6_4 && cat->criteria_count == 1 && cat->criteria[0]->goal == 0) {
            continue;
        }

        bool is_considered_complete_render = is_stat_section
                                                 ? cat->done
                                                 : ((cat->criteria_count > 0 && cat->all_template_criteria_met) || (
                                                        cat->criteria_count == 0 && cat->done));

        bool should_hide_parent_render = false;
        should_hide_parent_render =
                tracker_should_hide_by_mode(settings, cat->is_hidden, is_considered_complete_render);

        if (should_hide_parent_render) continue; // Skip if parent hidden based on mode

        // Check search filter
        bool parent_matches = category_matches_search(cat, t->search_buffer, is_stat_section, version);
        bool parent_is_linked = s_linked_top.count(cat->root_name) > 0;
        bool child_matches_render = false;
        bool child_is_linked_render = false;
        if (!parent_matches) {
            for (int j = 0; j < cat->criteria_count; j++) {
                TrackableItem *crit = cat->criteria[j];
                if (!crit) continue;

                bool should_hide_crit_render = false;
                should_hide_crit_render = tracker_should_hide_criterion(settings, crit);

                if (should_hide_crit_render) continue;

                if (item_matches_search(crit, t->search_buffer, subitem_effective_row(cat))) {
                    child_matches_render = true;
                    break;
                }
                std::string link_key = std::string(cat->root_name) + "\t" + crit->root_name;
                if (s_linked_sub.count(link_key)) {
                    child_is_linked_render = true;
                }
            }
        }

        if (parent_matches || parent_is_linked || child_matches_render || child_is_linked_render) {
            section_has_renderable_content = true;
            break; // Found at least one item to render, section is visible
        }
    }

    if (!section_has_renderable_content) return; // Hide section if no items match filters


    ImGuiIO &io = ImGui::GetIO();

    // Use the locked width if layout is locked
    float wrapping_width = t->layout_locked ? t->locked_layout_width : (io.DisplaySize.x / t->zoom_level);


    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    ImU32 text_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                settings->text_color.a);
    ImU32 text_color_faded = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                      ADVANCELY_FADED_ALPHA);
    ImU32 icon_tint_faded = IM_COL32(255, 255, 255, ADVANCELY_FADED_ALPHA);
    float scale_factor; // Declare scale_factor here

    // Define checkbox colors from settings
    ImU32 checkmark_color = text_color;
    ImU32 checkbox_fill_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                         ADVANCELY_FADED_ALPHA);
    ImU32 checkbox_hover_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                          (int)fminf(255.0f, ADVANCELY_FADED_ALPHA + 60));


    // Call the modified separator function with calculated counts
    if (!settings->use_manual_layout) {
        // Only if not in manual mode
        if (is_post_run_section) {
            render_section_separator(t, settings, current_y, section_title, text_color, -1, total_visible_count,
                                     -1, -1);
        } else {
            render_section_separator(t, settings, current_y, section_title, text_color,
                                     completed_count, total_visible_count,
                                     section_has_sub_items ? completed_sub_count : -1, // Pass -1 if no sub-items
                                     section_has_sub_items ? total_visible_sub_count : -1);
        }
    }


    // --- Calculate Uniform Item Width (based on items that will be rendered) ---
    // IMPORTANT: Width calculation logic must remain consistent regardless of LOD.
    // It calculates based on "what would be shown" to prevent layout jumps.
    float uniform_item_width = 0.0f;
    const float horizontal_spacing = 8.0f; // Define the default spacing

    // Check if custom width is enabled for THIS section
    TrackerSection section_id = is_post_run_section
                                    ? SECTION_POST_RUN_STATS
                                    : is_stat_section
                                    ? SECTION_STATS
                                    : (strcmp(section_title, "Recipes") == 0 ? SECTION_RECIPES : SECTION_ADVANCEMENTS);
    if (settings->tracker_section_custom_width_enabled[section_id]) {
        // Use fixed width from settings
        uniform_item_width = settings->tracker_section_custom_item_width[section_id];
        // Ensure it's at least the icon width
        if (uniform_item_width < 96.0f) uniform_item_width = 96.0f;
    } else {
        for (int i = 0; i < count; i++) {
            TrackableCategory *cat = categories[i];

            if (!cat) continue;

            // Skip hidden legacy stats
            if (is_stat_section && version <= MC_VERSION_1_6_4 && cat->criteria_count == 1 && cat->criteria[0]->goal ==
                0) {
                continue;
            }

            // Parent Hiding Logic (for rendering visibility)
            bool is_considered_complete_render = is_stat_section
                                                     ? cat->done
                                                     : ((cat->criteria_count > 0 && cat->all_template_criteria_met) || (
                                                            cat->criteria_count == 0 && cat->done));

            bool parent_should_hide_render = false;
            parent_should_hide_render = tracker_should_hide_by_mode(settings, cat->is_hidden,
                                                                    is_considered_complete_render);
            if (parent_should_hide_render) continue;

            // Search Filter (for rendering visibility)
            bool parent_reveals_children = category_reveals_children(cat, t->search_buffer, is_stat_section, version);
            bool parent_matches = category_matches_search(cat, t->search_buffer, is_stat_section, version);
            bool parent_is_linked = s_linked_top.count(cat->root_name) > 0;
            bool child_matches_render = false;
            bool child_is_linked_width = false;
            if (!parent_matches) {
                for (int j = 0; j < cat->criteria_count; j++) {
                    TrackableItem *crit = cat->criteria[j];
                    if (!crit) continue;

                    // Apply the same hiding logic here as in the rendering pass
                    bool crit_should_hide_render = false;
                    crit_should_hide_render = tracker_should_hide_criterion(settings, crit);

                    if (crit_should_hide_render) continue;

                    // Now, check both hiding status AND the search term (criteria are Row 1)
                    if (item_matches_search(crit, t->search_buffer, subitem_effective_row(cat))) {
                        child_matches_render = true;
                        break;
                    }
                    std::string link_key = std::string(cat->root_name) + "\t" + crit->root_name;
                    if (s_linked_sub.count(link_key)) {
                        child_is_linked_width = true;
                    }
                }
            }
            if (!parent_matches && !parent_is_linked && !child_matches_render && !child_is_linked_width)
                continue; // Skip if nothing matches

            // --- Calculate width needed by this item ---
            float required_width = 0.0f;

            // Determine if this is a simple stat category
            bool is_simple_stat_category = is_stat_section && cat->is_single_stat_category;

            // --- Calculate width needed for PARENT text (using main font size) ---
            float parent_text_required_width = 0.0f;
            parent_text_required_width = fmaxf(parent_text_required_width,
                                               tracker_cached_name_width(
                                                   cat->display_name, cat->cached_name_w, cat->cached_name_w_font,
                                                   settings->tracker_font_size, t->tracker_font->LegacySize));

            // Calculate width for the progress text below the parent
            char progress_text_width_calc[32] = "";
            if (is_simple_stat_category && cat->criteria_count == 1) {
                // Simple stat progress text calculation
                TrackableItem *crit = cat->criteria[0];
                if (crit->goal > 0 && !item_progress_hidden(crit)) {
                    snprintf(progress_text_width_calc, sizeof(progress_text_width_calc), "(%d / %d)", crit->progress,
                             crit->goal);
                } else if (crit->goal == -1) {
                    snprintf(progress_text_width_calc, sizeof(progress_text_width_calc), "(%d)", crit->progress);
                }
            } else if (!is_simple_stat_category) {
                // Complex stat or Advancement (uses group-collapsed total for advancements;
                // identical to criteria_count for stats since they don't support groups).
                if (cat->criteria_progress_total > 0) {
                    snprintf(progress_text_width_calc, sizeof(progress_text_width_calc), "(%d / %d)",
                             cat->completed_criteria_count, cat->criteria_progress_total);
                }
            }
            // Scale for progress text width calculation
            float progress_text_actual_width = tracker_cached_text_width(progress_text_width_calc,
                                                                         cat->cached_prog_text,
                                                                         (int) sizeof(cat->cached_prog_text),
                                                                         cat->cached_prog_w, cat->cached_prog_font,
                                                                         settings->tracker_sub_font_size,
                                                                         t->tracker_font->LegacySize);
            parent_text_required_width = fmaxf(parent_text_required_width, progress_text_actual_width);
            // Ensure width accommodates progress text

            float children_max_required_width = 0.0f;

            // Check children widths ONLY for complex items
            if (!is_simple_stat_category && cat->criteria_count > 0) {
                for (int j = 0; j < cat->criteria_count; j++) {
                    TrackableItem *crit = cat->criteria[j];
                    // Child Hiding Logic (for width calculation)
                    bool crit_should_hide_width = false;
                    crit_should_hide_width = tracker_should_hide_criterion(settings, crit);

                    // Also check if this specific child matches search if parent didn't
                    std::string crit_link_key = std::string(cat->root_name) + "\t" + crit->root_name;
                    bool crit_matches_search = parent_reveals_children
                                               || (child_matches_render && item_matches_search(
                                                       crit, t->search_buffer, subitem_effective_row(cat)))
                                               || s_linked_sub.count(crit_link_key);

                    if (crit && !crit_should_hide_width && crit_matches_search) {
                        // Use sub_font_size for calculations here
                        float sub_font_size = settings->tracker_sub_font_size;
                        float crit_text_width = tracker_cached_name_width(crit->display_name, crit->cached_name_w,
                                                                          crit->cached_name_w_font,
                                                                          sub_font_size, t->tracker_font->LegacySize);

                        char crit_progress_text_width[32] = "";
                        if (is_stat_section) {
                            // Only calculate progress width for sub-stats
                            if (crit->goal > 0 && !item_progress_hidden(crit)) {
                                snprintf(crit_progress_text_width, sizeof(crit_progress_text_width), "(%d / %d)",
                                         crit->progress,
                                         crit->goal);
                            } else if (crit->goal == -1) {
                                snprintf(crit_progress_text_width, sizeof(crit_progress_text_width), "(%d)",
                                         crit->progress);
                            }
                        }
                        float crit_progress_width = tracker_cached_text_width(crit_progress_text_width,
                                                                              crit->cached_prog_text,
                                                                              (int) sizeof(crit->cached_prog_text),
                                                                              crit->cached_prog_w,
                                                                              crit->cached_prog_font, sub_font_size,
                                                                              t->tracker_font->LegacySize);
                        float checkbox_width = (is_stat_section && !cat->is_post_run && cat->criteria_count > 1)
                                                   ? (20 + 4)
                                                   : 0;
                        // Checkbox + padding
                        float total_crit_width = 32 + 4 + checkbox_width + crit_text_width + (
                                                     crit_progress_width > 0 ? 4 + crit_progress_width : 0);
                        // Icon + padding + checkbox + text + progress

                        children_max_required_width = fmaxf(children_max_required_width, total_crit_width);
                    }
                }
            }
            // Determine final required width
            // It's the maximum of the parent's text needs OR the children's needs
            required_width = fmaxf(parent_text_required_width, children_max_required_width);

            // Ensure minimum width accommodates the 96px background for all items
            uniform_item_width = fmaxf(uniform_item_width, fmaxf(96.0f, required_width));
            // Ensure minimum width for icon bg
        }
        // Add default spacing ONLY in dynamic mode +8 pixels
        uniform_item_width += horizontal_spacing;
    }
    // --- End of Width Calculation ---

    // --- GLOBAL HYBRID SHIFT ---
    float padding = 50.0f;
    float wrap_limit = wrapping_width - padding;
    if (settings->use_manual_layout) {
        padding = get_global_safe_x(t);

        // Auto-layout items start to the right of the manual block, so the wrap limit has to be
        // measured from that start. Otherwise they collapse into a single column.
        wrap_limit = padding + fmaxf(wrapping_width - 100.0f, uniform_item_width);
    }
    float current_x = padding, row_max_height = 0.0f;

    // Adjust vertical spacing -> need to do this for all render_*_section functions
    const float vertical_spacing = settings->tracker_vertical_spacing; // Changed from 16.0f

    // Pre-calculate line heights once per frame (Optimization)
    // Assuming single-line text, the height is simply the font size.
    const float main_text_line_height = settings->tracker_font_size;
    const float sub_text_line_height = settings->tracker_sub_font_size;

    // complex_pass = false -> Render all advancements/stats with no criteria or sub-stats (simple items)
    // complex_pass = true -> Render all advancements/stats with criteria or sub-stats (complex items)
    auto render_pass = [&](bool complex_pass) {
        for (int i = 0; i < count; i++) {
            TrackableCategory *cat = categories[i];

            if (!cat) continue;

            // Skip hidden legacy stats
            if (is_stat_section && version <= MC_VERSION_1_6_4 && cat->criteria_count == 1 && cat->criteria[0]->goal ==
                0) {
                continue;
            }

            bool is_complex = is_stat_section ? !cat->is_single_stat_category : (cat->criteria_count > 0);
            if (is_complex != complex_pass) continue;

            // --- Parent Hiding Logic (for rendering) ---
            bool is_considered_complete_render = is_stat_section
                                                     ? cat->done
                                                     : ((cat->criteria_count > 0 && cat->all_template_criteria_met) || (
                                                            cat->criteria_count == 0 && cat->done));


            bool should_hide_parent_render = false;
            should_hide_parent_render = tracker_should_hide_by_mode(settings, cat->is_hidden,
                                                                    is_considered_complete_render);
            if (should_hide_parent_render) continue;

            // --- Search Filtering (for rendering) ---
            // A genuine text match on the parent reveals ALL its children, as do the multi-stat
            // keywords; any other indicator match (e.g. "r2"/"r3") keeps the category atomic, so
            // its Row 1 criteria stay hidden.
            bool parent_reveals_children = category_reveals_children(cat, t->search_buffer, is_stat_section, version);
            bool parent_matches = category_matches_search(cat, t->search_buffer, is_stat_section, version);
            bool parent_is_linked = s_linked_top.count(cat->root_name) > 0;
            std::vector<TrackableItem *> matching_children; // Children that match search or are linked
            bool child_matches_search = false; // Flag if any child matches search
            bool any_child_linked = false;
            if (!parent_reveals_children) {
                for (int j = 0; j < cat->criteria_count; j++) {
                    TrackableItem *crit = cat->criteria[j];
                    if (!crit) continue;

                    bool should_hide_crit_render = false;
                    should_hide_crit_render = tracker_should_hide_criterion(settings, crit);

                    if (should_hide_crit_render) continue;

                    bool crit_search =
                            item_matches_search(crit, t->search_buffer, subitem_effective_row(cat));
                    std::string crit_link_key = std::string(cat->root_name) + "\t" + crit->root_name;
                    bool crit_linked = s_linked_sub.count(crit_link_key) > 0;

                    if (crit_search || crit_linked) {
                        matching_children.push_back(crit);
                        if (crit_search) child_matches_search = true;
                        if (crit_linked) any_child_linked = true;
                    }
                }
            }
            if (!parent_matches && !parent_is_linked && !child_matches_search && !any_child_linked) continue;
            // Skip if neither parent nor any child matches search or is linked

            // --- PREPARE CHILDREN LIST ---
            std::vector<TrackableItem *> children_to_render;
            if (parent_reveals_children) {
                // Text search matches parent → show ALL visible children (existing behavior)
                for (int j = 0; j < cat->criteria_count; ++j) {
                    TrackableItem *crit = cat->criteria[j];
                    if (!crit) continue;
                    bool should_hide_crit_render = false;
                    should_hide_crit_render = tracker_should_hide_criterion(settings, crit);
                    if (!should_hide_crit_render) children_to_render.push_back(crit);
                }
            } else {
                // Only matching/linked children (parent_is_linked adds NO children)
                children_to_render = matching_children;
            }

            // Count how many children are manually placed vs unplaced
            int unplaced_criteria_count = 0;
            bool has_manual_child = false;
            for (TrackableItem *crit: children_to_render) {
                // Disable scroll list if ANY part of the item is dragged
                if (settings->use_manual_layout && (crit->icon_pos.is_set || crit->text_pos.is_set ||
                                                    crit->progress_pos.is_set)) {
                    has_manual_child = true;
                }

                // ONLY remove the item from the vertical list height if the ICON is placed
                if (settings->use_manual_layout && crit->icon_pos.is_set) {
                    // It's detached, don't count it
                } else {
                    unplaced_criteria_count++;
                }
            }


            // --- Item Height Calculation (OPTIMIZED: Math only, no ImGui calls) ---

            // 1. Snapshot Text check
            bool has_snapshot_text = false;
            if (!is_stat_section && version <= MC_VERSION_1_6_4 && !settings->using_stats_per_world_legacy) {
                if (cat->done) has_snapshot_text = true;
            }

            // 2. Progress Text check
            bool has_progress_text = false;
            if (is_stat_section) {
                if (is_complex) {
                    has_progress_text = true; // Multi-stat always has counter
                } else if (cat->criteria_count == 1) {
                    TrackableItem *crit = cat->criteria[0];
                    if ((crit->goal > 0 && !item_progress_hidden(crit)) || crit->goal == -1) has_progress_text = true;
                }
            } else {
                if (cat->criteria_count > 0) has_progress_text = true;
            }

            // Base icon + Main text + Padding
            bool cat_name_empty = cat->display_name[0] == '\0';
            float item_height = 96.0f + main_text_line_height + 4.0f;
            if (has_snapshot_text) item_height += sub_text_line_height + 4.0f;
            if (has_progress_text) item_height += sub_text_line_height + 4.0f;

            // --- Layout and Culling ---
            // Per-position hiding for manual layout
            bool layout_hiding_active = tracker_layout_hiding_active(settings, is_considered_complete_render);
            bool hide_icon_in_layout = settings->use_manual_layout && cat->icon_pos.is_hidden_in_layout &&
                                       layout_hiding_active;
            bool hide_text_in_layout = settings->use_manual_layout && cat->text_pos.is_hidden_in_layout &&
                                       layout_hiding_active;
            bool hide_progress_in_layout = settings->use_manual_layout && cat->progress_pos.is_hidden_in_layout &&
                                           layout_hiding_active;

            // A fully hidden parent takes its sub-items with it, but only the ones that ride along with
            // it. Sub-item elements with their own position are independent and stay visible.
            bool parent_fully_hidden_in_layout = hide_icon_in_layout && hide_text_in_layout &&
                                                 (!has_progress_text || hide_progress_in_layout);

            bool is_simple_stat = is_stat_section && cat->is_single_stat_category;
            bool collapse_hidden_rows = is_complex && !is_simple_stat && !has_manual_child &&
                                        unplaced_criteria_count > settings->scrollable_list_threshold;
            int listed_criteria_count = unplaced_criteria_count;
            if (collapse_hidden_rows) {
                for (TrackableItem *crit: children_to_render) {
                    if (crit && tracker_sub_item_fully_hidden_in_layout(settings, crit, is_stat_section,
                                                                        parent_fully_hidden_in_layout)) {
                        listed_criteria_count--;
                    }
                }
            }

            bool use_scrolling_list = false;
            // Height for each criterion row. The configurable spacing only ever adds to the base
            // row height, so rows can never overlap.
            float single_criterion_height = 36.0f + fmaxf(0.0f, settings->tracker_criteria_vertical_spacing);
            float criteria_list_height = 0.0f; // The pixel height the list will take up

            // ONLY expand parent height based on UNPLACED criteria!
            // Skip for simple stat categories — their single criterion is rendered
            // as inline progress text, not as a sub-item row.
            if (listed_criteria_count > 0 && !is_simple_stat) {
                item_height += 12.0f; // Initial padding before criteria list

                // Check if we exceed the threshold AND no children are manually placed
                if (is_complex && listed_criteria_count > settings->scrollable_list_threshold && !has_manual_child) {
                    use_scrolling_list = true;
                    criteria_list_height = (float) settings->scrollable_list_threshold * single_criterion_height;
                } else {
                    criteria_list_height = (float) listed_criteria_count * single_criterion_height;
                }
                item_height += criteria_list_height;
            }

            // Sub-items still missing are floated to the top of the auto-flowed list and the finished
            // ones sink to the bottom. This covers every automatic list, not just the ones long enough
            // to scroll: a two-row category reorders the same way a fifty-row one does. Anything
            // carrying manual coordinates is left alone (has_manual_child), so a position the user
            // placed by hand is never re-sorted out from under them, and a simple stat has no sub-item
            // rows to order in the first place.
            // Which side sinks follows the hiding mode's own idea of "done", so "Invert Hiding Mode"
            // flips this along with everything else. Stable, so the template order survives inside
            // each of the two groups.
            if (settings->tracker_list_incomplete_first && is_complex && !is_simple_stat && !has_manual_child) {
                std::stable_partition(children_to_render.begin(), children_to_render.end(),
                                      [settings](const TrackableItem *crit) {
                                          return crit && !tracker_is_faded_by_mode(settings, crit->done);
                                      });
            }


            bool has_independent_child_element = false;
            if (parent_fully_hidden_in_layout && is_complex) {
                for (TrackableItem *crit: children_to_render) {
                    if (!crit) continue;
                    bool crit_hiding_active = tracker_layout_hiding_active(settings, crit->done);
                    if ((crit->icon_pos.is_set && !(crit->icon_pos.is_hidden_in_layout && crit_hiding_active)) ||
                        (crit->text_pos.is_set && !(crit->text_pos.is_hidden_in_layout && crit_hiding_active)) ||
                        (crit->progress_pos.is_set && !(crit->progress_pos.is_hidden_in_layout && crit_hiding_active))) {
                        has_independent_child_element = true;
                        break;
                    }
                }
            }

            // Skip auto-layout items that are fully hidden in manual layout
            if (parent_fully_hidden_in_layout && !cat->icon_pos.is_set && !has_independent_child_element) {
                continue;
            }

            float item_x = current_x;
            float item_y = current_y;

            if (settings->use_manual_layout && cat->icon_pos.is_set) {
                ImVec2 anchor_off = get_anchor_offset(cat->icon_pos.anchor, 96.0f, 96.0f);
                item_x = cat->icon_pos.x + anchor_off.x;
                item_y = cat->icon_pos.y + anchor_off.y;
            } else if (parent_fully_hidden_in_layout) {
                // Only alive for its independently placed sub-items, so it must not leave a hole in the grid
            } else {
                // Procedural Auto-Layout Wrapping
                if (current_x > padding && (current_x + uniform_item_width) > wrap_limit) {
                    current_x = padding;
                    current_y += row_max_height;
                    row_max_height = 0.0f;
                    item_x = current_x;
                    item_y = current_y;
                }
                // Update procedural layout cursors
                current_x += uniform_item_width;
                row_max_height = fmaxf(row_max_height, item_height + vertical_spacing);
            }

            ImVec2 screen_pos = ImVec2((item_x * t->zoom_level) + t->camera_offset.x,
                                       (item_y * t->zoom_level) + t->camera_offset.y);

            // Culling logic
            ImVec2 item_size_on_screen = ImVec2(uniform_item_width * t->zoom_level, item_height * t->zoom_level);


            bool is_visible_on_screen = !(screen_pos.x > io.DisplaySize.x || (screen_pos.x + item_size_on_screen.x) < 0
                                          ||
                                          screen_pos.y > io.DisplaySize.y || (screen_pos.y + item_size_on_screen.y) <
                                          0);

            // Disable coarse parent culling in manual layout so detached text/criteria don't vanish
            if (settings->use_manual_layout) {
                is_visible_on_screen = true;
            }


            // --- Rendering Core Logic (Only if visible) ---
            if (is_visible_on_screen) {
                // --- Text String Construction (Only needed if visible) ---
                char snapshot_text[8] = "";
                if (has_snapshot_text) {
                    if (cat->done && !cat->done_in_snapshot) { strcpy(snapshot_text, "(New)"); } else if (cat->done) {
                        strcpy(snapshot_text, "(Old)");
                    }
                }

                char progress_text[32] = "";
                if (has_progress_text) {
                    if (is_stat_section) {
                        if (is_complex) {
                            snprintf(progress_text, sizeof(progress_text), "(%d / %d)", cat->completed_criteria_count,
                                     cat->criteria_count);
                        } else if (cat->criteria_count == 1) {
                            TrackableItem *crit = cat->criteria[0];
                            if (crit->goal > 0)
                                snprintf(progress_text, sizeof(progress_text), "(%d / %d)",
                                         crit->progress, crit->goal);
                            else if (crit->goal == -1)
                                snprintf(progress_text, sizeof(progress_text), "(%d)",
                                         crit->progress);
                        }
                    } else {
                        // Advancement progress is group-collapsed (matches criteria_count when no groups).
                        snprintf(progress_text, sizeof(progress_text), "(%d / %d)", cat->completed_criteria_count,
                                 cat->criteria_progress_total);
                    }
                }

                // Get Text Sizes for Centering (only measure if the text will be drawn; is_complex needs it for criteria layout)
                bool show_main_text = (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) && !hide_text_in_layout;
                bool show_snapshot_text = has_snapshot_text && !hide_text_in_layout &&
                                          (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD);
                bool show_progress_text = has_progress_text && !hide_progress_in_layout &&
                                          (t->zoom_level > LOD_TEXT_SUB_THRESHOLD);
                bool need_text_sizes = show_main_text || show_snapshot_text || show_progress_text || is_complex;

                ImVec2 text_size = ImVec2(0.0f, 0.0f);
                ImVec2 progress_text_size = ImVec2(0.0f, 0.0f);
                ImVec2 snapshot_text_size = ImVec2(0.0f, 0.0f);
                if (need_text_sizes) {
                    SET_FONT_SCALE(settings->tracker_font_size, t->tracker_font->LegacySize);
                    text_size = ImGui::CalcTextSize(cat->display_name);
                    RESET_FONT_SCALE();

                    SET_FONT_SCALE(settings->tracker_sub_font_size, t->tracker_font->LegacySize);
                    progress_text_size = ImGui::CalcTextSize(progress_text);
                    snapshot_text_size = ImGui::CalcTextSize(snapshot_text);
                    RESET_FONT_SCALE();
                }

                ImVec2 bg_size = ImVec2(96.0f, 96.0f);

                // Select texture *pair* and render
                SDL_Texture *static_bg = t->adv_bg;
                AnimatedTexture *anim_bg = t->adv_bg_anim;

                if (is_considered_complete_render || cat->is_post_run) {
                    static_bg = t->adv_bg_done;
                    anim_bg = t->adv_bg_done_anim;
                } else {
                    bool has_progress = false;
                    if (is_complex) {
                        has_progress = cat->completed_criteria_count > 0;
                    } else if (is_stat_section && cat->criteria_count == 1) {
                        has_progress = cat->criteria[0]->progress > 0;
                    }
                    if (has_progress) {
                        static_bg = t->adv_bg_half_done;
                        anim_bg = t->adv_bg_half_done_anim;
                    }
                }

                // Now render the correct one
                SDL_Texture *texture_to_draw = static_bg;
                if (anim_bg && anim_bg->frame_count > 0) {
                    // Standard GIF Frame Selection Logic
                    if (anim_bg->delays && anim_bg->total_duration > 0) {
                        Uint32 current_ticks = SDL_GetTicks();
                        Uint32 elapsed_time = current_ticks % anim_bg->total_duration;
                        int current_frame = 0;
                        Uint32 time_sum = 0;
                        for (int frame_idx = 0; frame_idx < anim_bg->frame_count; ++frame_idx) {
                            time_sum += anim_bg->delays[frame_idx];
                            if (elapsed_time < time_sum) {
                                current_frame = frame_idx;
                                break;
                            }
                        }
                        texture_to_draw = anim_bg->frames[current_frame];
                    } else {
                        texture_to_draw = anim_bg->frames[0];
                    }
                }

                // Render Background (Always Visible)
                bool fade_cat_icon = tracker_vle_fades_element(t, cat->icon_pos);
                int cat_icon_vtx = draw_list->VtxBuffer.Size;
                ImVec2 bg_max = ImVec2(screen_pos.x + bg_size.x * t->zoom_level,
                                       screen_pos.y + bg_size.y * t->zoom_level);
                if (!hide_icon_in_layout && texture_to_draw && rect_on_screen(screen_pos, bg_max, io.DisplaySize))
                    draw_list->AddImage((void *) texture_to_draw, screen_pos, bg_max);

                // Render Main Icon (Animated or Static) - Always Visible
                // --- Start GIF Frame Selection Logic (Main Icon) ---
                if (cat->anim_texture && cat->anim_texture->frame_count > 0) {
                    if (cat->anim_texture->delays && cat->anim_texture->total_duration > 0) {
                        Uint32 current_ticks = SDL_GetTicks();
                        Uint32 elapsed_time = current_ticks % cat->anim_texture->total_duration;
                        int current_frame = 0;
                        Uint32 time_sum = 0;
                        for (int frame_idx = 0; frame_idx < cat->anim_texture->frame_count; ++frame_idx) {
                            time_sum += cat->anim_texture->delays[frame_idx];
                            if (elapsed_time < time_sum) {
                                current_frame = frame_idx;
                                break;
                            }
                        }
                        texture_to_draw = cat->anim_texture->frames[current_frame];
                    } else {
                        // Fallback if no timing info
                        texture_to_draw = cat->anim_texture->frames[0];
                    }
                } else if (cat->texture) {
                    // Static texture
                    texture_to_draw = cat->texture;
                }
                // --- End GIF Frame Selection Logic (Main Icon) ---

                if (texture_to_draw) {
                    // --- Start Icon Scaling and Centering Logic (Main Icon 64x64 box) ---
                    float tex_w = 0.0f, tex_h = 0.0f;
                    SDL_GetTextureSize(texture_to_draw, &tex_w, &tex_h);
                    ImVec2 target_box_size = ImVec2(settings->adv_icon_size * t->zoom_level,
                                                    settings->adv_icon_size * t->zoom_level);
                    // Target box size on screen
                    float scale_factor = 1.0f;
                    if (tex_w > 0 && tex_h > 0) {
                        // Avoid division by zero
                        scale_factor = fminf(target_box_size.x / tex_w, target_box_size.y / tex_h);
                    }
                    ImVec2 scaled_size = ImVec2(tex_w * scale_factor, tex_h * scale_factor); // Scaled size on screen
                    ImVec2 box_p_min = ImVec2(screen_pos.x + settings->adv_icon_offset_x * t->zoom_level,
                                              screen_pos.y + settings->adv_icon_offset_y * t->zoom_level);
                    ImVec2 icon_padding = ImVec2((target_box_size.x - scaled_size.x) * 0.5f,
                                                 (target_box_size.y - scaled_size.y) * 0.5f); // Padding within the box
                    ImVec2 p_min = ImVec2(box_p_min.x + icon_padding.x, box_p_min.y + icon_padding.y);
                    // Final top-left for drawing
                    ImVec2 p_max = ImVec2(p_min.x + scaled_size.x, p_min.y + scaled_size.y);
                    // Final bottom-right for drawing
                    if (!hide_icon_in_layout && rect_on_screen(p_min, p_max, io.DisplaySize))
                        draw_list->AddImage((void *) texture_to_draw, p_min, p_max);
                    // --- End Icon Scaling and Centering Logic (Main Icon) ---
                }

                // Coop: contributor face in the merged view, bottom-right of the
                // 96x96 background. Advancements use cat->first_contributor_uuid
                // (simple = first completer; complex = current leader). Simple
                // stats (criteria_count == 1) have no per-criterion checkbox so
                // step 4's right-of-checkbox face never fires for them — show the
                // sole-criterion's highest_contributor_uuid here instead, gated on
                // HIGHEST merge mode.
                const char *face_uuid = nullptr;
                if (!is_stat_section) {
                    bool adv_credit = (cat->criteria_count == 0)
                                          ? cat->done
                                          : cat->completed_criteria_count > 0;
                    if (adv_credit && cat->first_contributor_uuid[0] != '\0') {
                        face_uuid = cat->first_contributor_uuid;
                    }
                } else if (cat->criteria_count == 1 &&
                           settings->coop_stat_merge == COOP_STAT_HIGHEST) {
                    TrackableItem *only = cat->criteria[0];
                    if (only && only->progress != 0 && only->highest_contributor_uuid[0] != '\0') {
                        face_uuid = only->highest_contributor_uuid;
                    }
                }
                if (face_uuid &&
                    settings->coop_show_contributor_faces &&
                    t->selected_coop_player_idx == -1 && t->selected_coop_ghost_idx == -1 && !hide_icon_in_layout &&
                    g_coop_ctx && coop_net_get_state(g_coop_ctx) != COOP_NET_IDLE &&
                    t->zoom_level > settings->coop_face_lod_threshold) {
                    CoopLobbyPlayer face_lobby[COOP_MAX_LOBBY];
                    int face_lc = coop_net_get_lobby_players(g_coop_ctx, face_lobby, COOP_MAX_LOBBY);
                    AccountType face_acc = ACCOUNT_ONLINE;
                    for (int li = 0; li < face_lc; li++) {
                        if (strcmp(face_lobby[li].uuid, face_uuid) == 0) {
                            face_acc = face_lobby[li].is_offline ? ACCOUNT_OFFLINE : ACCOUNT_ONLINE;
                            break;
                        }
                    }
                    SDL_Texture *face_tex = skin_cache_get_face(face_uuid, face_acc);
                    if (face_tex) {
                        const float face_native = settings->coop_face_size;
                        const float face_pad = 4.0f;
                        float fx, fy;
                        switch (settings->coop_face_corner) {
                            case COOP_FACE_CORNER_TOP_RIGHT:
                                fx = bg_size.x - face_native - face_pad;
                                fy = face_pad;
                                break;
                            case COOP_FACE_CORNER_BOTTOM_LEFT:
                                fx = face_pad;
                                fy = bg_size.y - face_native - face_pad;
                                break;
                            case COOP_FACE_CORNER_BOTTOM_RIGHT:
                            default:
                                fx = bg_size.x - face_native - face_pad;
                                fy = bg_size.y - face_native - face_pad;
                                break;
                        }
                        ImVec2 face_min = ImVec2(screen_pos.x + fx * t->zoom_level,
                                                 screen_pos.y + fy * t->zoom_level);
                        ImVec2 face_max = ImVec2(face_min.x + face_native * t->zoom_level,
                                                 face_min.y + face_native * t->zoom_level);
                        if (rect_on_screen(face_min, face_max, io.DisplaySize))
                            draw_list->AddImage((void *) face_tex, face_min, face_max);
                    }
                }
                if (fade_cat_icon) tracker_fade_vertices_since(draw_list, cat_icon_vtx, VLE_HIDDEN_ELEMENT_ALPHA);

                // --- VISUAL LAYOUT DRAGGING (PARENT ICON) ---
                char drag_id[256];
                const char *cat_type = is_stat_section
                                           ? "Stat"
                                           : (version <= MC_VERSION_1_11_2 ? "Achievement" : "Advancement");
                const char *crit_type = is_stat_section
                                            ? "Sub-Stat"
                                            : (version <= MC_VERSION_1_11_2 ? "Achievement" : "Criterion");
                const char *cat_type_label = cat->is_post_run ? "Post-Run Stat" : nullptr;
                const char *crit_type_label = cat->is_post_run ? "Post-Run Sub-Stat" : nullptr;
                snprintf(drag_id, sizeof(drag_id), "drag_cat_icon_%s_%s", is_stat_section ? "stat" : "adv",
                         cat->root_name);
                handle_visual_layout_dragging(t, drag_id, screen_pos,
                                              ImVec2(bg_size.x * t->zoom_level, bg_size.y * t->zoom_level),
                                              cat->icon_pos, cat_type, cat->display_name, "Icon",
                                              cat->root_name, nullptr, nullptr, nullptr, cat_type_label);
                // Nothing is drawn here when the manual layout hides the icon, so nothing to explain.
                if (!hide_icon_in_layout) {
                    tracker_show_goal_description(t, screen_pos, bg_max, is_stat_section ? 's' : 'a',
                                                  cat->root_name);
                }

                // --- TEXT CENTERING AND POSITIONING ---
                float text_x_center = screen_pos.x + (bg_size.x * t->zoom_level) * 0.5f;
                float current_text_y = screen_pos.y + bg_size.y * t->zoom_level + (4.0f * t->zoom_level);
                float auto_text_x_center = text_x_center;
                float auto_text_y = current_text_y;
                float main_font_size = settings->tracker_font_size;
                float sub_font_size = settings->tracker_sub_font_size;

                ImU32 current_text_color = tracker_is_faded_by_mode(settings, is_considered_complete_render)
                                               ? text_color_faded
                                               : text_color;

                if (settings->use_manual_layout && cat->text_pos.is_set) {
                    ImVec2 text_anchor_off = get_anchor_offset(cat->text_pos.anchor, text_size.x, text_size.y);
                    text_x_center = ((cat->text_pos.x + text_anchor_off.x) * t->zoom_level) + t->camera_offset.x + (
                                        text_size.x * t->zoom_level) * 0.5f;
                    current_text_y = ((cat->text_pos.y + text_anchor_off.y) * t->zoom_level) + t->camera_offset.y;
                }

                // Main Name
                ImVec2 main_text_pos = ImVec2(text_x_center - (text_size.x * t->zoom_level) * 0.5f, current_text_y);
                ImVec2 main_text_screen_size = ImVec2(text_size.x * t->zoom_level, text_size.y * t->zoom_level);
                bool draw_main_text = t->zoom_level > LOD_TEXT_MAIN_THRESHOLD && !hide_text_in_layout &&
                                      !cat_name_empty;
                if (!draw_main_text && tracker_layout_capture_active(t))
                    record_auto_layout_rect(t, cat->text_pos, main_text_pos, main_text_screen_size);
                if (draw_main_text) {
                    if (text_reveal_ok(main_text_pos,
                                       ImVec2(main_text_pos.x + text_size.x * t->zoom_level,
                                              main_text_pos.y + text_size.y * t->zoom_level),
                                       reveal_anchor(settings, cat->text_pos, ANCHOR_TOP_CENTER), io.DisplaySize,
                                       settings, t)) {
                        int cat_text_vtx = draw_list->VtxBuffer.Size;
                        draw_list->AddText(nullptr, main_font_size * t->zoom_level,
                                           main_text_pos, current_text_color, cat->display_name);
                        if (tracker_vle_fades_element(t, cat->text_pos))
                            tracker_fade_vertices_since(draw_list, cat_text_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                    }

                    // --- VISUAL LAYOUT DRAGGING (PARENT TEXT) ---
                    snprintf(drag_id, sizeof(drag_id), "drag_cat_text_%s_%s", is_stat_section ? "stat" : "adv",
                             cat->root_name);
                    handle_visual_layout_dragging(t, drag_id, main_text_pos, main_text_screen_size,
                                                  cat->text_pos, cat_type, cat->display_name, "Text",
                                                  cat->root_name, nullptr, nullptr, &cat->icon_pos, cat_type_label);
                    tracker_show_goal_description(t, main_text_pos,
                                                  ImVec2(main_text_pos.x + main_text_screen_size.x,
                                                         main_text_pos.y + main_text_screen_size.y),
                                                  is_stat_section ? 's' : 'a', cat->root_name);
                }
                // The lines below the name continue under it, or take the name's automatic spot under
                // the icon when it takes none (even if it has coordinates of its own). current_text_y keeps
                // the unshifted flow so the criteria list below stays where it always was.
                bool cat_name_takes_line = tracker_name_takes_line(cat->display_name, hide_text_in_layout);
                current_text_y += text_size.y * t->zoom_level + 4.0f * t->zoom_level; // ADVANCE LAYOUT
                float sub_line_x_center = cat_name_takes_line ? text_x_center : auto_text_x_center;
                float sub_line_y = cat_name_takes_line ? current_text_y : auto_text_y;

                // Snapshot Text
                if (has_snapshot_text && !hide_text_in_layout) {
                    if (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) {
                        ImVec2 snap_text_pos = ImVec2(sub_line_x_center - (snapshot_text_size.x * t->zoom_level) * 0.5f,
                                                      sub_line_y);
                        if (text_reveal_ok(snap_text_pos,
                                           ImVec2(snap_text_pos.x + snapshot_text_size.x * t->zoom_level,
                                                  snap_text_pos.y + snapshot_text_size.y * t->zoom_level),
                                           ANCHOR_TOP_CENTER, io.DisplaySize, settings, t))
                            draw_list->AddText(nullptr, sub_font_size * t->zoom_level,
                                               snap_text_pos, text_color_faded, snapshot_text);
                    }
                    current_text_y += snapshot_text_size.y * t->zoom_level + 4.0f * t->zoom_level;
                    sub_line_y += snapshot_text_size.y * t->zoom_level + 4.0f * t->zoom_level;
                }

                // Progress Text
                if (has_progress_text) {
                    float prog_x_center = sub_line_x_center;
                    float prog_y = sub_line_y;
                    float prog_flow_shift = current_text_y - sub_line_y;

                    // Apply manual progress_pos if set
                    if (settings->use_manual_layout && cat->progress_pos.is_set) {
                        prog_flow_shift = 0.0f;
                        ImVec2 prog_anchor_off = get_anchor_offset(cat->progress_pos.anchor, progress_text_size.x,
                                                                   progress_text_size.y);
                        prog_x_center = ((cat->progress_pos.x + prog_anchor_off.x) * t->zoom_level) + t->camera_offset.x
                                        + (
                                            progress_text_size.x * t->zoom_level) * 0.5f;
                        prog_y = ((cat->progress_pos.y + prog_anchor_off.y) * t->zoom_level) + t->camera_offset.y;
                    }

                    ImVec2 prog_text_pos = ImVec2(prog_x_center - (progress_text_size.x * t->zoom_level) * 0.5f,
                                                  prog_y);
                    ImVec2 prog_screen_size = ImVec2(progress_text_size.x * t->zoom_level,
                                                     progress_text_size.y * t->zoom_level);
                    bool draw_progress = !hide_progress_in_layout && t->zoom_level > LOD_TEXT_SUB_THRESHOLD;
                    if (!draw_progress && tracker_layout_capture_active(t))
                        record_auto_layout_rect(t, cat->progress_pos, prog_text_pos, prog_screen_size);

                    if (!hide_progress_in_layout) {
                        if (t->zoom_level > LOD_TEXT_SUB_THRESHOLD) {
                            if (text_reveal_ok(prog_text_pos,
                                               ImVec2(prog_text_pos.x + progress_text_size.x * t->zoom_level,
                                                      prog_text_pos.y + progress_text_size.y * t->zoom_level),
                                               reveal_anchor(settings, cat->progress_pos, ANCHOR_TOP_CENTER),
                                               io.DisplaySize, settings, t)) {
                                int cat_prog_vtx = draw_list->VtxBuffer.Size;
                                draw_list->AddText(nullptr, sub_font_size * t->zoom_level,
                                                   prog_text_pos, current_text_color, progress_text);
                                if (tracker_vle_fades_element(t, cat->progress_pos))
                                    tracker_fade_vertices_since(draw_list, cat_prog_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                            }

                            // --- VISUAL LAYOUT DRAGGING (PARENT PROGRESS) ---
                            snprintf(drag_id, sizeof(drag_id), "drag_cat_prog_%s_%s", is_stat_section ? "stat" : "adv",
                                     cat->root_name);
                            handle_visual_layout_dragging(t, drag_id, prog_text_pos, prog_screen_size,
                                                          cat->progress_pos, cat_type, cat->display_name, "Progress",
                                                          cat->root_name, nullptr, nullptr,
                                                          tracker_progress_hierarchy_parent(
                                                              cat_name_takes_line, cat->icon_pos,
                                                              cat->text_pos), cat_type_label);
                        }
                        current_text_y = prog_y + prog_flow_shift + progress_text_size.y * t->zoom_level +
                                         4.0f * t->zoom_level;
                    }
                }

                // Render Criteria/Sub-Stats (if complex and visible)
                if (is_complex && !children_to_render.empty()) {
                    float sub_item_y_offset_world = item_y + (current_text_y - screen_pos.y) / t->zoom_level + 8.0f;

                    // --- SCROLLING SETUP ---
                    ImVec2 list_min_screen, list_max_screen;
                    float total_content_height_logical = (float) listed_criteria_count * single_criterion_height;
                    float visible_height_logical = criteria_list_height;
                    float max_scroll_logical = total_content_height_logical - visible_height_logical;
                    if (max_scroll_logical < 0) max_scroll_logical = 0;

                    if (use_scrolling_list) {
                        list_min_screen = ImVec2(screen_pos.x,
                                                 (sub_item_y_offset_world * t->zoom_level) + t->camera_offset.y);
                        list_max_screen = ImVec2(screen_pos.x + (uniform_item_width * t->zoom_level),
                                                 list_min_screen.y + (criteria_list_height * t->zoom_level));

                        if (!t->map_interactions_blocked &&
                            ImGui::IsMouseHoveringRect(list_min_screen, list_max_screen) && max_scroll_logical > 0) {
                            t->is_hovering_scrollable_list = true;
                            if (io.MouseWheel != 0.0f)
                                cat->scroll_y -= io.MouseWheel * settings->tracker_list_scroll_speed;
                        }

                        if (cat->scroll_y < 0.0f) cat->scroll_y = 0.0f;
                        if (cat->scroll_y > max_scroll_logical) cat->scroll_y = max_scroll_logical;

                        draw_list->PushClipRect(list_min_screen, list_max_screen, true);
                    }

                    // Sub-item elements without a position of their own ride along with the parent, so
                    // in the Visual Layout Editor they are faded whenever the whole parent would be hidden.
                    bool vle_parent_faded = t->is_visual_layout_editing &&
                                            cat->icon_pos.is_hidden_in_layout && cat->text_pos.is_hidden_in_layout &&
                                            (!has_progress_text || cat->progress_pos.is_hidden_in_layout);

                    int render_index = 0; // Needed for relative positioning of UNPLACED items
                    for (TrackableItem *crit: children_to_render) {
                        if (!crit) continue;

                        auto vle_fades_crit = [&](const ManualPos &pos) {
                            return tracker_vle_fades_element(t, pos) ||
                                   (vle_parent_faded && !pos.is_set);
                        };

                        bool is_manually_placed =
                                settings->use_manual_layout && crit->icon_pos.is_set;
                        bool crit_layout_hiding_active = tracker_layout_hiding_active(settings, crit->done);
                        // An element with its own position is independent: only its own "Hide" toggle
                        // applies. Without one it rides along with the parent and inherits its state.
                        bool hide_crit_icon_in_layout =
                                settings->use_manual_layout &&
                                ((crit->icon_pos.is_hidden_in_layout && crit_layout_hiding_active) ||
                                 (!crit->icon_pos.is_set && parent_fully_hidden_in_layout));
                        bool hide_crit_text_in_layout =
                                settings->use_manual_layout &&
                                ((crit->text_pos.is_hidden_in_layout && crit_layout_hiding_active) ||
                                 (!crit->text_pos.is_set && parent_fully_hidden_in_layout));
                        // A hidden name does not take its progress with it: the progress moves into
                        // the name's spot instead, just like when the name is empty.
                        bool hide_crit_progress_in_layout =
                                settings->use_manual_layout &&
                                ((crit->progress_pos.is_hidden_in_layout && crit_layout_hiding_active) ||
                                 (!crit->progress_pos.is_set && parent_fully_hidden_in_layout));
                        bool crit_name_takes_spot = tracker_name_takes_line(crit->display_name,
                                                                            hide_crit_text_in_layout);

                        if (collapse_hidden_rows && !is_manually_placed &&
                            tracker_sub_item_fully_hidden_in_layout(settings, crit, is_stat_section,
                                                                    parent_fully_hidden_in_layout)) {
                            continue;
                        }

                        float item_screen_y = 0.0f;
                        if (!is_manually_placed) {
                            float relative_y = (float) render_index * single_criterion_height;
                            item_screen_y = ((sub_item_y_offset_world + relative_y) * t->zoom_level) + t->camera_offset.
                                            y;

                            if (use_scrolling_list) {
                                item_screen_y -= (cat->scroll_y * t->zoom_level);
                                float item_h_screen = single_criterion_height * t->zoom_level;
                                if (item_screen_y + item_h_screen < list_min_screen.y || item_screen_y > list_max_screen
                                    .y) {
                                    render_index++; // Must tick up for culled items to maintain scroll position!
                                    continue;
                                }
                            }
                        }

                        ImVec2 crit_base_pos_screen;
                        if (is_manually_placed) {
                            ImVec2 crit_icon_anchor_off = get_anchor_offset(crit->icon_pos.anchor, 32.0f, 32.0f);
                            crit_base_pos_screen = ImVec2(
                                ((crit->icon_pos.x + crit_icon_anchor_off.x) * t->zoom_level) + t->camera_offset.x,
                                ((crit->icon_pos.y + crit_icon_anchor_off.y) * t->zoom_level) + t->camera_offset.y);
                        } else {
                            crit_base_pos_screen = ImVec2((item_x * t->zoom_level) + t->camera_offset.x, item_screen_y);
                        }

                        float current_element_x_screen = crit_base_pos_screen.x;

                        bool fade_crit_icon = vle_fades_crit(crit->icon_pos);
                        int crit_icon_vtx = draw_list->VtxBuffer.Size;

                        // LOD for Sub-Item Icon
                        if (t->zoom_level > LOD_ICON_DETAIL_THRESHOLD && !hide_crit_icon_in_layout) {
                            // RENDER ACTUAL ICON
                            SDL_Texture *crit_texture_to_draw = nullptr;
                            // --- Start GIF Frame Selection Logic (Child Icon) ---
                            if (crit->anim_texture && crit->anim_texture->frame_count > 0) {
                                if (crit->anim_texture->delays && crit->anim_texture->total_duration > 0) {
                                    Uint32 current_ticks = SDL_GetTicks();
                                    Uint32 elapsed_time = current_ticks % crit->anim_texture->total_duration;
                                    int current_frame = 0;
                                    Uint32 time_sum = 0;
                                    for (int frame_idx = 0; frame_idx < crit->anim_texture->frame_count; ++frame_idx) {
                                        time_sum += crit->anim_texture->delays[frame_idx];
                                        if (elapsed_time < time_sum) {
                                            current_frame = frame_idx;
                                            break;
                                        }
                                    }
                                    crit_texture_to_draw = crit->anim_texture->frames[current_frame];
                                } else {
                                    // Fallback if no timing info
                                    crit_texture_to_draw = crit->anim_texture->frames[0];
                                }
                            } else if (crit->texture) {
                                // Static texture
                                crit_texture_to_draw = crit->texture;
                            }
                            // --- End GIF Frame Selection Logic (Child Icon) ---


                            if (crit_texture_to_draw) {
                                // --- Start Icon Scaling and Centering Logic (Child Icon 32x32 box) ---
                                float tex_w = 0.0f, tex_h = 0.0f;
                                SDL_GetTextureSize(crit_texture_to_draw, &tex_w, &tex_h);
                                ImVec2 target_box_size = ImVec2(32.0f * t->zoom_level, 32.0f * t->zoom_level);
                                // Target box size on screen
                                float scale_factor = 1.0f;
                                if (tex_w > 0 && tex_h > 0) {
                                    // Avoid division by zero
                                    scale_factor = fminf(target_box_size.x / tex_w, target_box_size.y / tex_h);
                                }
                                ImVec2 scaled_size = ImVec2(tex_w * scale_factor, tex_h * scale_factor);
                                // Scaled size on screen
                                // Padding is calculated relative to the 32x32 box, no offset needed here
                                ImVec2 icon_padding = ImVec2((target_box_size.x - scaled_size.x) * 0.5f,
                                                             (target_box_size.y - scaled_size.y) * 0.5f);
                                ImVec2 p_min = ImVec2(crit_base_pos_screen.x + icon_padding.x,
                                                      crit_base_pos_screen.y + icon_padding.y);
                                // Final top-left for drawing
                                ImVec2 p_max = ImVec2(p_min.x + scaled_size.x, p_min.y + scaled_size.y);
                                // Final bottom-right for drawing
                                ImU32 icon_tint = tracker_is_faded_by_mode(settings, crit->done)
                                                      ? icon_tint_faded
                                                      : IM_COL32_WHITE; // Apply fade if done
                                if (rect_on_screen(p_min, p_max, io.DisplaySize))
                                    draw_list->AddImage((void *) crit_texture_to_draw, p_min, p_max, ImVec2(0, 0),
                                                        ImVec2(1, 1),
                                                        icon_tint);
                                // --- End Icon Scaling and Centering Logic (Child Icon) ---
                            }

                            // Shared icon: when this criterion's icon content is identical to a
                            // criterion of another goal (crit->is_shared, hash-detected), its parent's
                            // icon is drawn in the corner of the sub-item box so the two stay tellable
                            // apart. Mirrors the overlay's shared icon. Capped by the box it sits in.
                            // Skipped when the shared icon would be identical on another sharer, unless kept.
                            if (crit->is_shared && settings->tracker_shared_icon_size > 0.0f &&
                                (!crit->is_shared_same_parent || settings->tracker_shared_icon_keep_redundant)) {
                                SDL_Texture *shared_texture_to_draw = nullptr;
                                if (cat->anim_texture && cat->anim_texture->frame_count > 0) {
                                    if (cat->anim_texture->delays && cat->anim_texture->total_duration > 0) {
                                        Uint32 shared_ticks = SDL_GetTicks();
                                        Uint32 shared_elapsed = shared_ticks % cat->anim_texture->total_duration;
                                        int shared_frame = 0;
                                        Uint32 shared_sum = 0;
                                        for (int frame_idx = 0; frame_idx < cat->anim_texture->frame_count;
                                             ++frame_idx) {
                                            shared_sum += cat->anim_texture->delays[frame_idx];
                                            if (shared_elapsed < shared_sum) {
                                                shared_frame = frame_idx;
                                                break;
                                            }
                                        }
                                        shared_texture_to_draw = cat->anim_texture->frames[shared_frame];
                                    } else {
                                        shared_texture_to_draw = cat->anim_texture->frames[0];
                                    }
                                } else if (cat->texture) {
                                    shared_texture_to_draw = cat->texture;
                                }

                                if (shared_texture_to_draw) {
                                    float shared_size = settings->tracker_shared_icon_size;
                                    if (shared_size > TRACKER_SUB_ICON_BOX_SIZE)
                                        shared_size = TRACKER_SUB_ICON_BOX_SIZE;
                                    ImVec2 s_min = crit_base_pos_screen;
                                    ImVec2 s_max = ImVec2(s_min.x + shared_size * t->zoom_level,
                                                          s_min.y + shared_size * t->zoom_level);
                                    ImU32 shared_tint = tracker_is_faded_by_mode(settings, crit->done)
                                                            ? icon_tint_faded
                                                            : IM_COL32_WHITE;
                                    if (rect_on_screen(s_min, s_max, io.DisplaySize))
                                        draw_list->AddImage((void *) shared_texture_to_draw, s_min, s_max,
                                                            ImVec2(0, 0), ImVec2(1, 1), shared_tint);
                                }
                            }
                        } else if (!hide_crit_icon_in_layout) {
                            // RENDER SIMPLIFIED SQUARE (Average Color Placeholder)
                            // Since we don't have the exact average color calculated, use a generic color
                            // A faded text color works well to represent "something is here"
                            ImU32 avg_placeholder_color = IM_COL32(settings->text_color.r, settings->text_color.g,
                                                                   settings->text_color.b, 100);
                            // 32x32 box size
                            ImVec2 p_min = crit_base_pos_screen;
                            ImVec2 p_max = ImVec2(p_min.x + 32.0f * t->zoom_level, p_min.y + 32.0f * t->zoom_level);
                            if (rect_on_screen(p_min, p_max, io.DisplaySize))
                                draw_list->AddRectFilled(p_min, p_max, avg_placeholder_color);
                        }
                        if (fade_crit_icon)
                            tracker_fade_vertices_since(draw_list, crit_icon_vtx, VLE_HIDDEN_ELEMENT_ALPHA);

                        // --- VISUAL LAYOUT DRAGGING (CRIT ICON) ---
                        snprintf(drag_id, sizeof(drag_id), "drag_crit_icon_%s_%s", cat->root_name, crit->root_name);
                        handle_visual_layout_dragging(t, drag_id, crit_base_pos_screen,
                                                      ImVec2(32.0f * t->zoom_level, 32.0f * t->zoom_level),
                                                      crit->icon_pos, crit_type, crit->display_name,
                                                      "Icon", crit->root_name,
                                                      cat->display_name, cat->root_name, &cat->icon_pos,
                                                      crit_type_label);

                        if (!hide_crit_icon_in_layout) {
                            current_element_x_screen += 32.0f * t->zoom_level + 4.0f * t->zoom_level;
                            // Icon width + padding
                        }

                        // Coop: parent-advancement leader face beside each criterion.
                        // Reuses cat->first_contributor_uuid (current leader of the
                        // complex advancement). Mode rule:
                        //   - HIDE_ALL_COMPLETED: face on every visible criterion
                        //     (completed ones are filtered out by children_to_render,
                        //     so this effectively rides on uncompleted criteria,
                        //     keeping the leader visible while the parent is partial).
                        //   - HIDE_ONLY_TEMPLATE_HIDDEN / SHOW_ALL: only on completed
                        //     criteria, since uncompleted criteria don't yet belong
                        //     to anyone.
                        // Position mirrors the sub-stat HIGHEST face: right of the
                        // icon in default flow (advances current_element_x_screen so
                        // text shifts over); just-left of the crit text in manual
                        // layout when crit->text_pos.is_set (see deferred render
                        // alongside stat_face_follows_text below).
                        bool adv_crit_face_eligible = !is_stat_section &&
                                                      settings->coop_show_contributor_faces &&
                                                      t->selected_coop_player_idx == -1 && t->selected_coop_ghost_idx ==
                                                      -1 &&
                                                      g_coop_ctx &&
                                                      coop_net_get_state(g_coop_ctx) != COOP_NET_IDLE &&
                                                      cat->first_contributor_uuid[0] != '\0' &&
                                                      t->zoom_level > settings->coop_face_lod_threshold &&
                                                      (settings->goal_hiding_mode == HIDE_ALL_COMPLETED ||
                                                       settings->goal_hiding_mode == SHOW_ONLY_INCOMPLETE ||
                                                       crit->done);
                        bool adv_crit_face_follows_text = settings->use_manual_layout && crit->text_pos.is_set;
                        if (adv_crit_face_eligible && !adv_crit_face_follows_text) {
                            CoopLobbyPlayer ac_lobby[COOP_MAX_LOBBY];
                            int ac_lc = coop_net_get_lobby_players(g_coop_ctx, ac_lobby, COOP_MAX_LOBBY);
                            AccountType ac_acc = ACCOUNT_ONLINE;
                            for (int li = 0; li < ac_lc; li++) {
                                if (strcmp(ac_lobby[li].uuid, cat->first_contributor_uuid) == 0) {
                                    ac_acc = ac_lobby[li].is_offline ? ACCOUNT_OFFLINE : ACCOUNT_ONLINE;
                                    break;
                                }
                            }
                            SDL_Texture *ac_tex = skin_cache_get_face(cat->first_contributor_uuid, ac_acc);
                            if (ac_tex) {
                                const float face_size = 20.0f;
                                ImVec2 face_min = ImVec2(current_element_x_screen,
                                                         crit_base_pos_screen.y + 6.0f * t->zoom_level);
                                ImVec2 face_max = ImVec2(face_min.x + face_size * t->zoom_level,
                                                         face_min.y + face_size * t->zoom_level);
                                if (rect_on_screen(face_min, face_max, io.DisplaySize))
                                    draw_list->AddImage((void *) ac_tex, face_min, face_max);
                                current_element_x_screen += face_size * t->zoom_level + 4.0f * t->zoom_level;
                            }
                        }


                        // Render Checkbox for Multi-Criteria Stats
                        // LOD: Hide checkbox if zoomed out too far (tied to MAIN text threshold as requested)
                        if (is_stat_section && !cat->is_post_run && cat->criteria_count > 1 &&
                            !hide_crit_icon_in_layout &&
                            t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) {
                            ImVec2 check_pos = ImVec2(current_element_x_screen,
                                                      crit_base_pos_screen.y + 6 * t->zoom_level);
                            ImRect checkbox_rect(
                                check_pos, ImVec2(check_pos.x + 20 * t->zoom_level, check_pos.y + 20 * t->zoom_level));
                            bool is_hovered = ImGui::IsMouseHoveringRect(checkbox_rect.Min, checkbox_rect.Max);
                            bool crit_cb_visible =
                                    rect_on_screen(checkbox_rect.Min, checkbox_rect.Max, io.DisplaySize) &&
                                    rect_in_reveal_radius(checkbox_rect.Min, checkbox_rect.Max,
                                                          settings->checkbox_reveal_enabled &&
                                                          !t->is_visual_layout_editing,
                                                          reveal_radius_screen_px(settings, t));

                            // Coop: face under the manual-completion checkbox when a
                            // single player ticked it. Drawn before the semi-transparent
                            // fill so the checkbox tint blends over the face.
                            if (crit->is_manually_completed &&
                                crit->manual_completer_uuid[0] != '\0' &&
                                settings->coop_show_contributor_faces &&
                                t->selected_coop_player_idx == -1 && t->selected_coop_ghost_idx == -1 &&
                                g_coop_ctx && coop_net_get_state(g_coop_ctx) != COOP_NET_IDLE) {
                                CoopLobbyPlayer mc_lobby[COOP_MAX_LOBBY];
                                int mc_lc = coop_net_get_lobby_players(g_coop_ctx, mc_lobby, COOP_MAX_LOBBY);
                                AccountType mc_acc = ACCOUNT_ONLINE;
                                for (int li = 0; li < mc_lc; li++) {
                                    if (strcmp(mc_lobby[li].uuid, crit->manual_completer_uuid) == 0) {
                                        mc_acc = mc_lobby[li].is_offline ? ACCOUNT_OFFLINE : ACCOUNT_ONLINE;
                                        break;
                                    }
                                }
                                SDL_Texture *mc_tex = skin_cache_get_face(crit->manual_completer_uuid, mc_acc);
                                if (mc_tex && crit_cb_visible) {
                                    draw_list->AddImage((void *) mc_tex, checkbox_rect.Min, checkbox_rect.Max);
                                }
                            }

                            // No hover highlight while in the visual layout editor: the checkbox can't be ticked there.
                            ImU32 check_fill = (is_hovered && !t->is_visual_layout_editing)
                                                   ? checkbox_hover_color
                                                   : checkbox_fill_color;
                            // Fade the outline and checkmark alongside the sub-stat's icon and text.
                            bool crit_cb_faded = tracker_is_faded_by_mode(settings, crit->done);
                            ImU32 crit_cb_outline_color = crit_cb_faded ? text_color_faded : text_color;
                            ImU32 crit_cb_checkmark_color = crit_cb_faded ? text_color_faded : checkmark_color;
                            if (crit_cb_visible) {
                                int crit_cb_vtx = draw_list->VtxBuffer.Size;
                                float cb_round = t->is_visual_layout_editing ? 0.0f : 3.0f * t->zoom_level;
                                draw_list->AddRectFilled(checkbox_rect.Min, checkbox_rect.Max, check_fill, cb_round);
                                if (!t->is_visual_layout_editing) {
                                    draw_list->AddRect(checkbox_rect.Min, checkbox_rect.Max, crit_cb_outline_color,
                                                       cb_round);
                                }

                                if (crit->is_manually_completed && !t->is_visual_layout_editing) {
                                    // Draw checkmark
                                    ImVec2 p1 = ImVec2(check_pos.x + 5 * t->zoom_level,
                                                       check_pos.y + 10 * t->zoom_level);
                                    ImVec2 p2 = ImVec2(check_pos.x + 9 * t->zoom_level,
                                                       check_pos.y + 15 * t->zoom_level);
                                    ImVec2 p3 = ImVec2(check_pos.x + 15 * t->zoom_level,
                                                       check_pos.y + 6 * t->zoom_level);
                                    draw_list->AddLine(p1, p2, crit_cb_checkmark_color, 2.0f * t->zoom_level);
                                    draw_list->AddLine(p2, p3, crit_cb_checkmark_color, 2.0f * t->zoom_level);
                                }
                                if (fade_crit_icon)
                                    tracker_fade_vertices_since(draw_list, crit_cb_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                            }

                            bool view_editable_self = tracker_view_editable_by_self(t, settings);
                            bool viewing_own_uuid = tracker_view_is_own_uuid(t, settings);
                            // HOST_ONLY blocks receivers except on their own per-UUID view.
                            bool rcv_host_only_stat = (settings->network_mode == NETWORK_RECEIVER &&
                                                       settings->coop_stat_checkbox == COOP_STAT_CHECKBOX_HOST_ONLY &&
                                                       !viewing_own_uuid);
                            // Co-op: Show tooltip for host-only stat checkboxes and/or cross-player view
                            if (is_hovered && (rcv_host_only_stat || !view_editable_self)) {
                                char tooltip_buf[224];
                                if (rcv_host_only_stat && !view_editable_self) {
                                    snprintf(tooltip_buf, sizeof(tooltip_buf),
                                             "Read-only: viewing another player, and stat checkboxes are set to Host Only.");
                                } else if (rcv_host_only_stat) {
                                    snprintf(tooltip_buf, sizeof(tooltip_buf),
                                             "Read-only: stat checkboxes are set to Host Only.");
                                } else if (settings->network_mode == NETWORK_RECEIVER) {
                                    snprintf(tooltip_buf, sizeof(tooltip_buf),
                                             "Read-only: viewing another player. Select your own name to edit.");
                                } else {
                                    snprintf(tooltip_buf, sizeof(tooltip_buf),
                                             "Read-only: viewing another player. Select 'All Players' or your own name to edit.");
                                }
                                ImGui::SetTooltip("%s", tooltip_buf);
                            }

                            // Hoisted out of the click test below so the sweep can reuse the exact
                            // same permission answer instead of a second copy that could drift.
                            bool rcv_in_lobby = (settings->network_mode == NETWORK_RECEIVER &&
                                                 g_coop_ctx && coop_net_get_state(g_coop_ctx) ==
                                                 COOP_NET_CONNECTED);
                            bool rcv_can_send = rcv_in_lobby &&
                                                (settings->coop_stat_checkbox == COOP_STAT_CHECKBOX_ANY_PLAYER ||
                                                 viewing_own_uuid);

                            // Offer this box to a completion sweep only when a real click on it would
                            // do something: on screen, interactive, and not blocked by a co-op rule.
                            // Deliberately not gated on the cursor reveal radius: that follows the
                            // mouse, so it would shrink a sweep to whatever sat near the release
                            // point. The sweep outlines every box it is about to change instead.
                            // A sweep already under way keeps registering while the cursor sits over
                            // another window, so releasing there still applies what the rectangle covered.
                            if (rect_on_screen(checkbox_rect.Min, checkbox_rect.Max, io.DisplaySize) &&
                                (!t->map_interactions_blocked || s_sweep_rect_active) &&
                                !t->is_visual_layout_editing &&
                                view_editable_self && !(rcv_in_lobby && !rcv_can_send)) {
                                sweep_register_target(SWEEP_TARGET_SUB_STAT, checkbox_rect.Min, checkbox_rect.Max,
                                                      cat, crit, crit->is_manually_completed);
                            }

                            // Deactivating left click when in visual editing mode
                            // Co-op: Receivers respect stat checkbox permission
                            if (!t->map_interactions_blocked && is_hovered &&
                                ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !t->
                                is_visual_layout_editing && view_editable_self) {
                                if (rcv_in_lobby && !rcv_can_send) {
                                    // Host-only mode + not viewing own UUID: clicking disabled for receivers
                                } else if (rcv_can_send) {
                                    // Any-player mode: send toggle request to host
                                    CoopCustomGoalModMsg mod = {};
                                    snprintf(mod.goal_root_name, sizeof(mod.goal_root_name), "%s", crit->root_name);
                                    snprintf(mod.parent_root_name, sizeof(mod.parent_root_name), "%s", cat->root_name);
                                    mod.action = COOP_MOD_TOGGLE;
                                    snprintf(mod.source_uuid, sizeof(mod.source_uuid), "%s",
                                             settings->local_player.uuid);
                                    coop_net_send_custom_goal_mod(g_coop_ctx, &mod);
                                    // Optimistic in-memory mutation: receivers render from
                                    // host snapshots, so update template_data directly for
                                    // instant feedback, AND register the goal as pending so
                                    // the next merge_coop_progress doesn't revert it before
                                    // the host's echo arrives (Hermes-fresh case).
                                    tracker_apply_mod_to_view(t, &mod);
                                    tracker_pending_mod_register(mod.parent_root_name,
                                                                 mod.goal_root_name, 2000);
                                } else if (settings->network_mode == NETWORK_HOST &&
                                           g_coop_ctx &&
                                           coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING) {
                                    // Host in coop: optimistic view mutation + queue for
                                    // batched persistence (drained in main.cpp's host-mod
                                    // loop). Direct settings.json writes per-click stalled
                                    // the UI when spamming counters during camera pans.
                                    CoopCustomGoalModMsg mod = {};
                                    snprintf(mod.goal_root_name, sizeof(mod.goal_root_name), "%s", crit->root_name);
                                    snprintf(mod.parent_root_name, sizeof(mod.parent_root_name), "%s", cat->root_name);
                                    mod.action = COOP_MOD_TOGGLE;
                                    snprintf(mod.source_uuid, sizeof(mod.source_uuid), "%s",
                                             settings->local_player.uuid);
                                    tracker_apply_mod_to_view(t, &mod);
                                    tracker_queue_host_mod(&mod);
                                    // No g_needs_update here: the batched drain in
                                    // main.cpp will trigger the re-read once it flushes.
                                } else {
                                    // Singleplayer: toggle locally
                                    crit->is_manually_completed = !crit->is_manually_completed;
                                    bool crit_naturally_done = (crit->goal > 0 && crit->progress >= crit->goal);
                                    crit->done = crit->is_manually_completed || crit_naturally_done;

                                    cat->completed_criteria_count = 0;
                                    for (int k = 0; k < cat->criteria_count; ++k) {
                                        if (cat->criteria[k]->done) cat->completed_criteria_count++;
                                    }
                                    bool all_children_done = (
                                        cat->criteria_count > 0 && cat->completed_criteria_count >= cat->
                                        criteria_count);
                                    cat->done = cat->is_manually_completed || all_children_done;

                                    SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
                                    settings_save(settings, t->template_data, SAVE_CONTEXT_ALL);
                                    SDL_SetAtomicInt(&g_coop_broadcast_needed, 1);
                                    SDL_SetAtomicInt(&g_game_data_changed, 1);
                                }
                            }
                        }

                        // ADVANCE LAYOUT EVEN IF THE LOD HIDES THE CHECKBOX (post-run stats never have one)
                        if (is_stat_section && !cat->is_post_run && cat->criteria_count > 1 &&
                            !hide_crit_icon_in_layout) {
                            current_element_x_screen += 20.0f * t->zoom_level + 4.0f * t->zoom_level;
                            // Checkbox width + padding
                        }

                        // Coop: highest-contributor face for the sub-stat. HIGHEST
                        // merge mode only; cumulative mode credits no single player.
                        // Position rules:
                        //   - Default flow: right of the checkbox (advances layout).
                        //   - Manual layout with text_pos set: travels with the
                        //     sub-stat text (drawn just to its left), since icon +
                        //     checkbox and text move independently in manual layout.
                        // LOD: gated by the per-user face LOD threshold, not by
                        // the checkbox LOD.
                        bool stat_face_eligible = is_stat_section && cat->criteria_count > 1 &&
                                                  settings->coop_show_contributor_faces &&
                                                  settings->coop_stat_merge == COOP_STAT_HIGHEST &&
                                                  t->selected_coop_player_idx == -1 && t->selected_coop_ghost_idx == -1
                                                  &&
                                                  g_coop_ctx &&
                                                  coop_net_get_state(g_coop_ctx) != COOP_NET_IDLE &&
                                                  crit->highest_contributor_uuid[0] != '\0' &&
                                                  crit->progress != 0 &&
                                                  t->zoom_level > settings->coop_face_lod_threshold;
                        bool stat_face_follows_text = settings->use_manual_layout && crit->text_pos.is_set;
                        if (stat_face_eligible && !stat_face_follows_text) {
                            CoopLobbyPlayer face_lobby[COOP_MAX_LOBBY];
                            int face_lc = coop_net_get_lobby_players(g_coop_ctx, face_lobby, COOP_MAX_LOBBY);
                            AccountType face_acc = ACCOUNT_ONLINE;
                            for (int li = 0; li < face_lc; li++) {
                                if (strcmp(face_lobby[li].uuid, crit->highest_contributor_uuid) == 0) {
                                    face_acc = face_lobby[li].is_offline ? ACCOUNT_OFFLINE : ACCOUNT_ONLINE;
                                    break;
                                }
                            }
                            SDL_Texture *face_tex = skin_cache_get_face(crit->highest_contributor_uuid, face_acc);
                            if (face_tex) {
                                const float face_size = 20.0f;
                                ImVec2 face_min = ImVec2(current_element_x_screen,
                                                         crit_base_pos_screen.y + 6.0f * t->zoom_level);
                                ImVec2 face_max = ImVec2(face_min.x + face_size * t->zoom_level,
                                                         face_min.y + face_size * t->zoom_level);
                                draw_list->AddImage((void *) face_tex, face_min, face_max);
                                current_element_x_screen += face_size * t->zoom_level + 4.0f * t->zoom_level;
                            }
                        }


                        // Render Child Text and Progress
                        // LOD: Check if zoom level is sufficient for sub-text
                        bool render_crit_text = !hide_crit_text_in_layout;
                        bool render_crit_progress = !hide_crit_progress_in_layout;
                        bool capture_crit_layout = tracker_layout_capture_active(t);
                        if (t->zoom_level > LOD_TEXT_SUB_THRESHOLD &&
                            (render_crit_text || render_crit_progress || capture_crit_layout)) {
                            ImU32 current_child_text_color = tracker_is_faded_by_mode(settings, crit->done)
                                                                 ? text_color_faded
                                                                 : text_color;

                            float scale_factor = (settings->tracker_font_size > 0.0f)
                                                     ? (settings->tracker_sub_font_size / settings->tracker_font_size)
                                                     : 1.0f;
                            ImGui::PushFont(t->tracker_font);
                            ImGui::SetWindowFontScale(scale_factor);
                            ImVec2 child_text_size = ImGui::CalcTextSize(crit->display_name);
                            ImGui::SetWindowFontScale(1.0f);
                            ImGui::PopFont();

                            float text_y_pos = crit_base_pos_screen.y + (
                                                   (32.0f * t->zoom_level) - (child_text_size.y * t->zoom_level)) *
                                               0.5f;
                            ImVec2 child_text_pos = ImVec2(current_element_x_screen, text_y_pos);
                            // The name's automatic spot next to the icon, which a name that takes no spot
                            // hands to its progress even when the name has coordinates of its own.
                            ImVec2 crit_auto_text_pos = child_text_pos;

                            // In manual layout the contributor face is part of the
                            // text's bounding box: left/center anchors place it on the
                            // left, right anchors flip it to the right edge. Otherwise
                            // the face would land on top of the criterion icon.
                            SDL_Texture *crit_text_face_tex = nullptr;
                            const char *crit_text_face_uuid = nullptr;
                            const float crit_face_size = 20.0f;
                            const float crit_face_pad = 4.0f;
                            if (settings->use_manual_layout && crit->text_pos.is_set) {
                                if (adv_crit_face_eligible && adv_crit_face_follows_text) {
                                    crit_text_face_uuid = cat->first_contributor_uuid;
                                } else if (stat_face_eligible && stat_face_follows_text) {
                                    crit_text_face_uuid = crit->highest_contributor_uuid;
                                }
                                if (crit_text_face_uuid && crit_text_face_uuid[0] != '\0') {
                                    CoopLobbyPlayer ctf_lobby[COOP_MAX_LOBBY];
                                    int ctf_lc = coop_net_get_lobby_players(g_coop_ctx, ctf_lobby, COOP_MAX_LOBBY);
                                    AccountType ctf_acc = ACCOUNT_ONLINE;
                                    for (int li = 0; li < ctf_lc; li++) {
                                        if (strcmp(ctf_lobby[li].uuid, crit_text_face_uuid) == 0) {
                                            ctf_acc = ctf_lobby[li].is_offline ? ACCOUNT_OFFLINE : ACCOUNT_ONLINE;
                                            break;
                                        }
                                    }
                                    crit_text_face_tex = skin_cache_get_face(crit_text_face_uuid, ctf_acc);
                                }
                            }
                            float crit_face_slot_w = crit_text_face_tex ? (crit_face_size + crit_face_pad) : 0.0f;
                            bool crit_face_on_right = false;
                            if (crit_text_face_tex) {
                                AnchorPoint a = crit->text_pos.anchor;
                                crit_face_on_right = (a == ANCHOR_TOP_RIGHT || a == ANCHOR_CENTER_RIGHT ||
                                                      a == ANCHOR_BOTTOM_RIGHT);
                            }
                            float crit_combined_w = child_text_size.x + crit_face_slot_w;
                            ImVec2 crit_combined_min_screen = ImVec2(current_element_x_screen, text_y_pos);
                            // Face position in screen coords, computed once layout is resolved
                            float crit_face_x_screen = 0.0f;

                            if (settings->use_manual_layout && crit->text_pos.is_set) {
                                ImVec2 crit_text_anchor_off = get_anchor_offset(
                                    crit->text_pos.anchor, crit_combined_w, child_text_size.y);
                                float combined_min_x_screen =
                                        ((crit->text_pos.x + crit_text_anchor_off.x) * t->zoom_level) + t->camera_offset
                                        .x;
                                float combined_min_y_screen =
                                        ((crit->text_pos.y + crit_text_anchor_off.y) * t->zoom_level) + t->camera_offset
                                        .y;
                                if (crit_face_on_right) {
                                    child_text_pos = ImVec2(combined_min_x_screen, combined_min_y_screen);
                                    crit_face_x_screen =
                                            combined_min_x_screen + (child_text_size.x + crit_face_pad) * t->zoom_level;
                                } else {
                                    child_text_pos = ImVec2(
                                        combined_min_x_screen + crit_face_slot_w * t->zoom_level,
                                        combined_min_y_screen);
                                    crit_face_x_screen = combined_min_x_screen;
                                }
                                crit_combined_min_screen = ImVec2(combined_min_x_screen, combined_min_y_screen);
                                current_element_x_screen = child_text_pos.x;
                            }

                            if (!crit_name_takes_spot && capture_crit_layout) {
                                record_auto_layout_rect(t, crit->text_pos, child_text_pos,
                                                        ImVec2(child_text_size.x * t->zoom_level,
                                                               child_text_size.y * t->zoom_level));
                            }

                            if (render_crit_text) {
                                if (crit_text_face_tex) {
                                    ImVec2 face_min = ImVec2(
                                        crit_face_x_screen,
                                        child_text_pos.y + (child_text_size.y * t->zoom_level -
                                                            crit_face_size * t->zoom_level) * 0.5f);
                                    ImVec2 face_max = ImVec2(face_min.x + crit_face_size * t->zoom_level,
                                                             face_min.y + crit_face_size * t->zoom_level);
                                    if (rect_on_screen(face_min, face_max, io.DisplaySize))
                                        draw_list->AddImage((void *) crit_text_face_tex, face_min, face_max);
                                }

                                // An empty name draws nothing and has no drag handle; the progress after
                                // it takes its spot.
                                if (crit_name_takes_spot) {
                                    if (text_reveal_ok(child_text_pos,
                                                       ImVec2(child_text_pos.x + child_text_size.x * t->zoom_level,
                                                              child_text_pos.y + child_text_size.y * t->zoom_level),
                                                       reveal_anchor(settings, crit->text_pos, ANCHOR_TOP_LEFT),
                                                       io.DisplaySize, settings, t)) {
                                        int crit_text_vtx = draw_list->VtxBuffer.Size;
                                        draw_list->AddText(nullptr, sub_font_size * t->zoom_level, child_text_pos,
                                                           current_child_text_color, crit->display_name);
                                        if (vle_fades_crit(crit->text_pos))
                                            tracker_fade_vertices_since(draw_list, crit_text_vtx,
                                                                        VLE_HIDDEN_ELEMENT_ALPHA);
                                    }

                                    // --- VISUAL LAYOUT DRAGGING (CRIT TEXT) ---
                                    snprintf(drag_id, sizeof(drag_id), "drag_crit_text_%s_%s", cat->root_name,
                                             crit->root_name);
                                    handle_visual_layout_dragging(t, drag_id, crit_combined_min_screen,
                                                                  ImVec2(crit_combined_w * t->zoom_level,
                                                                         child_text_size.y * t->zoom_level),
                                                                  crit->text_pos, crit_type, crit->display_name,
                                                                  "Text", crit->root_name,
                                                                  cat->display_name, cat->root_name, &crit->icon_pos,
                                                                  crit_type_label);

                                    current_element_x_screen += (child_text_size.x * t->zoom_level) +
                                            (4.0f * t->zoom_level);
                                }
                            }

                            char crit_progress_text[32] = "";
                            if (is_stat_section && (render_crit_progress || capture_crit_layout)) {
                                if (crit->goal > 0 && !item_progress_hidden(crit)) {
                                    snprintf(crit_progress_text, sizeof(crit_progress_text), "(%d / %d)",
                                             crit->progress, crit->goal);
                                } else if (crit->goal == -1) {
                                    snprintf(crit_progress_text, sizeof(crit_progress_text), "(%d)", crit->progress);
                                }

                                if (crit_progress_text[0] != '\0') {
                                    ImGui::PushFont(t->tracker_font);
                                    ImGui::SetWindowFontScale(scale_factor);
                                    ImVec2 crit_progress_size = ImGui::CalcTextSize(crit_progress_text);
                                    ImGui::SetWindowFontScale(1.0f);
                                    ImGui::PopFont();

                                    ImVec2 crit_progress_pos = crit_name_takes_spot
                                                                   ? ImVec2(current_element_x_screen, child_text_pos.y)
                                                                   : crit_auto_text_pos;
                                    if (settings->use_manual_layout && crit->progress_pos.is_set) {
                                        ImVec2 prog_anchor_off = get_anchor_offset(
                                            crit->progress_pos.anchor, crit_progress_size.x, crit_progress_size.y);
                                        crit_progress_pos = ImVec2(
                                            ((crit->progress_pos.x + prog_anchor_off.x) * t->zoom_level) + t->
                                            camera_offset.x,
                                            ((crit->progress_pos.y + prog_anchor_off.y) * t->zoom_level) + t->
                                            camera_offset.y);
                                    }

                                    ImVec2 crit_progress_screen_size = ImVec2(crit_progress_size.x * t->zoom_level,
                                                                              crit_progress_size.y * t->zoom_level);
                                    if (!render_crit_progress) {
                                        record_auto_layout_rect(t, crit->progress_pos, crit_progress_pos,
                                                                crit_progress_screen_size);
                                    } else {
                                        if (text_reveal_ok(crit_progress_pos,
                                                           ImVec2(crit_progress_pos.x + crit_progress_screen_size.x,
                                                                  crit_progress_pos.y + crit_progress_screen_size.y),
                                                           reveal_anchor(settings, crit->progress_pos, ANCHOR_TOP_LEFT),
                                                           io.DisplaySize, settings, t)) {
                                            int crit_prog_vtx = draw_list->VtxBuffer.Size;
                                            draw_list->AddText(nullptr, sub_font_size * t->zoom_level,
                                                               crit_progress_pos,
                                                               current_child_text_color, crit_progress_text);
                                            if (vle_fades_crit(crit->progress_pos))
                                                tracker_fade_vertices_since(draw_list, crit_prog_vtx,
                                                                            VLE_HIDDEN_ELEMENT_ALPHA);
                                        }

                                        snprintf(drag_id, sizeof(drag_id), "drag_crit_prog_%s_%s",
                                                 cat->root_name, crit->root_name);
                                        handle_visual_layout_dragging(t, drag_id, crit_progress_pos,
                                                                      crit_progress_screen_size,
                                                                      crit->progress_pos, crit_type,
                                                                      crit->display_name,
                                                                      "Progress", crit->root_name,
                                                                      cat->display_name, cat->root_name,
                                                                      tracker_progress_hierarchy_parent(
                                                                          crit_name_takes_spot,
                                                                          crit->icon_pos, crit->text_pos),
                                                                      crit_type_label);
                                    }
                                }
                            }
                        }

                        // Only advance the list gap for items actually sitting in the list
                        if (!is_manually_placed) {
                            render_index++;
                        }
                    } // End loop through children_to_render

                    // --- DRAW SCROLLBAR & POP CLIP ---
                    if (use_scrolling_list) {
                        draw_list->PopClipRect();

                        // Only draw if needed (and LOD allows)
                        if (total_content_height_logical > visible_height_logical && t->zoom_level > settings->
                            lod_icon_detail_threshold) {
                            // 1. Calculate Visual Dimensions (Screen Space)
                            float total_content_height_screen = total_content_height_logical * t->zoom_level;
                            float visible_height_screen = visible_height_logical * t->zoom_level;

                            float bar_width = 6.0f * t->zoom_level;
                            float bar_padding_right = 4.0f * t->zoom_level;
                            float bar_x = screen_pos.x + (uniform_item_width * t->zoom_level) - bar_width -
                                          bar_padding_right;
                            float bar_top_y = (sub_item_y_offset_world * t->zoom_level) + t->camera_offset.y;

                            // Calculate Handle Height
                            float handle_height_screen =
                                    visible_height_screen * (visible_height_screen / total_content_height_screen);
                            if (handle_height_screen < 10.0f * t->zoom_level)
                                handle_height_screen = 10.0f * t->zoom_level;

                            float available_scroll_track = visible_height_screen - handle_height_screen;

                            // 2. Interaction (Invisible Button)
                            // We place an invisible button over the ENTIRE scrollbar track to handle dragging robustly.
                            // SetCursorScreenPos tells ImGui where to place the next widget (our InvisibleButton).
                            ImGui::SetCursorScreenPos(ImVec2(bar_x - 2.0f * t->zoom_level, bar_top_y));
                            // Add padding for easier grabbing
                            ImGui::PushID(cat); // Ensure Unique ID per category

                            // Button covers the whole track height
                            ImGui::InvisibleButton("##scrollbar",
                                                   ImVec2(bar_width + 4.0f * t->zoom_level, visible_height_screen));

                            bool is_active = ImGui::IsItemActive(); // Held down
                            bool is_hovered = ImGui::IsItemHovered(); // Hovered

                            if (is_active) {
                                t->is_hovering_scrollable_list = true; // Block main map zoom while dragging

                                // Calculate ratio: How many logical pixels of content = 1 screen pixel of track movement?
                                // Max Scroll (Logical) / Track Space (Screen)
                                float max_scroll_logical = total_content_height_logical - visible_height_logical;

                                if (available_scroll_track > 0.1f) {
                                    float pixels_to_logical_scale = max_scroll_logical / available_scroll_track;

                                    // Apply Delta: This ensures smooth dragging relative to mouse movement
                                    cat->scroll_y += io.MouseDelta.y * pixels_to_logical_scale;
                                }
                            } else if (is_hovered) {
                                t->is_hovering_scrollable_list = true; // Block zoom if just hovering bar
                            }

                            ImGui::PopID();

                            // 3. Clamp Scroll (Ensure we stay in bounds after drag)
                            float max_scroll_logical = total_content_height_logical - visible_height_logical;
                            if (cat->scroll_y < 0.0f) cat->scroll_y = 0.0f;
                            if (cat->scroll_y > max_scroll_logical) cat->scroll_y = max_scroll_logical;

                            // 4. Draw Visuals
                            // Recalculate handle Y position based on the clamped scroll
                            float scroll_ratio = (max_scroll_logical > 0) ? (cat->scroll_y / max_scroll_logical) : 0.0f;
                            float handle_y = bar_top_y + (scroll_ratio * available_scroll_track);

                            // Colors based on State
                            ImU32 track_color = IM_COL32(settings->text_color.r, settings->text_color.g,
                                                         settings->text_color.b, 30); // Faint track
                            ImU32 handle_color;

                            if (is_active) {
                                // Active (Dragging): High opacity
                                handle_color = IM_COL32(settings->text_color.r, settings->text_color.g,
                                                        settings->text_color.b, 200);
                            } else if (is_hovered) {
                                // Hovered: Medium opacity
                                handle_color = IM_COL32(settings->text_color.r, settings->text_color.g,
                                                        settings->text_color.b, 150);
                            } else {
                                // Default: User-defined faded alpha (usually 100)
                                handle_color = IM_COL32(settings->text_color.r, settings->text_color.g,
                                                        settings->text_color.b, ADVANCELY_FADED_ALPHA);
                            }

                            // Draw Track Background
                            draw_list->AddRectFilled(
                                ImVec2(bar_x, bar_top_y),
                                ImVec2(bar_x + bar_width, bar_top_y + visible_height_screen),
                                track_color,
                                4.0f * t->zoom_level // Rounded
                            );

                            // Draw Handle
                            draw_list->AddRectFilled(
                                ImVec2(bar_x, handle_y),
                                ImVec2(bar_x + bar_width, handle_y + handle_height_screen),
                                handle_color,
                                4.0f * t->zoom_level
                            );
                        }
                    }
                } // End if (is_complex && visible_criteria_render_count > 0)


                // Render Parent Checkbox for Stats (single or multi)
                // LOD: Hide parent checkbox if zoomed out too far (tied to main text threshold)
                if (is_stat_section && !cat->is_post_run && !hide_icon_in_layout &&
                    t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) {
                    ImVec2 check_pos_parent = ImVec2(screen_pos.x + 4 * t->zoom_level,
                                                     screen_pos.y + 4 * t->zoom_level); // Top-left corner
                    ImRect checkbox_rect_parent(check_pos_parent,
                                                ImVec2(check_pos_parent.x + 20 * t->zoom_level,
                                                       check_pos_parent.y + 20 * t->zoom_level));
                    bool is_hovered_parent = ImGui::IsMouseHoveringRect(checkbox_rect_parent.Min,
                                                                        checkbox_rect_parent.Max);
                    bool parent_cb_visible = rect_on_screen(checkbox_rect_parent.Min, checkbox_rect_parent.Max,
                                                            io.DisplaySize) &&
                                             rect_in_reveal_radius(checkbox_rect_parent.Min, checkbox_rect_parent.Max,
                                                                   settings->checkbox_reveal_enabled &&
                                                                   !t->is_visual_layout_editing,
                                                                   reveal_radius_screen_px(settings, t));

                    // Coop: face under the full-goal manual-completion checkbox when
                    // a single player ticked it. Drawn before the semi-transparent
                    // fill so the checkbox tint blends over the face.
                    if (cat->is_manually_completed &&
                        cat->manual_completer_uuid[0] != '\0' &&
                        settings->coop_show_contributor_faces &&
                        t->selected_coop_player_idx == -1 && t->selected_coop_ghost_idx == -1 &&
                        g_coop_ctx && coop_net_get_state(g_coop_ctx) != COOP_NET_IDLE) {
                        CoopLobbyPlayer mcp_lobby[COOP_MAX_LOBBY];
                        int mcp_lc = coop_net_get_lobby_players(g_coop_ctx, mcp_lobby, COOP_MAX_LOBBY);
                        AccountType mcp_acc = ACCOUNT_ONLINE;
                        for (int li = 0; li < mcp_lc; li++) {
                            if (strcmp(mcp_lobby[li].uuid, cat->manual_completer_uuid) == 0) {
                                mcp_acc = mcp_lobby[li].is_offline ? ACCOUNT_OFFLINE : ACCOUNT_ONLINE;
                                break;
                            }
                        }
                        SDL_Texture *mcp_tex = skin_cache_get_face(cat->manual_completer_uuid, mcp_acc);
                        if (mcp_tex && parent_cb_visible) {
                            draw_list->AddImage((void *) mcp_tex, checkbox_rect_parent.Min, checkbox_rect_parent.Max);
                        }
                    }

                    // No hover highlight while in the visual layout editor: the checkbox can't be ticked there.
                    ImU32 check_fill_parent = (is_hovered_parent && !t->is_visual_layout_editing)
                                                  ? checkbox_hover_color
                                                  : checkbox_fill_color;
                    if (parent_cb_visible) {
                        int parent_cb_vtx = draw_list->VtxBuffer.Size;
                        float cb_round_parent = t->is_visual_layout_editing ? 0.0f : 3.0f * t->zoom_level;
                        draw_list->AddRectFilled(checkbox_rect_parent.Min, checkbox_rect_parent.Max, check_fill_parent,
                                                 cb_round_parent);
                        if (!t->is_visual_layout_editing) {
                            draw_list->AddRect(checkbox_rect_parent.Min, checkbox_rect_parent.Max, text_color,
                                               cb_round_parent);
                        }

                        if (cat->is_manually_completed && !t->is_visual_layout_editing) {
                            // Draw checkmark
                            ImVec2 p1 = ImVec2(check_pos_parent.x + 5 * t->zoom_level,
                                               check_pos_parent.y + 10 * t->zoom_level);
                            ImVec2 p2 = ImVec2(check_pos_parent.x + 9 * t->zoom_level,
                                               check_pos_parent.y + 15 * t->zoom_level);
                            ImVec2 p3 = ImVec2(check_pos_parent.x + 15 * t->zoom_level,
                                               check_pos_parent.y + 6 * t->zoom_level);
                            draw_list->AddLine(p1, p2, checkmark_color, 2.0f * t->zoom_level);
                            draw_list->AddLine(p2, p3, checkmark_color, 2.0f * t->zoom_level);
                        }
                        if (tracker_vle_fades_element(t, cat->icon_pos))
                            tracker_fade_vertices_since(draw_list, parent_cb_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                    }

                    bool view_editable_self_p = tracker_view_editable_by_self(t, settings);
                    bool viewing_own_uuid_p = tracker_view_is_own_uuid(t, settings);
                    bool rcv_host_only_stat_p = (settings->network_mode == NETWORK_RECEIVER &&
                                                 settings->coop_stat_checkbox == COOP_STAT_CHECKBOX_HOST_ONLY &&
                                                 !viewing_own_uuid_p);
                    // Co-op: Show tooltip for host-only stat checkboxes and/or cross-player view
                    if (is_hovered_parent && (rcv_host_only_stat_p || !view_editable_self_p)) {
                        char tooltip_buf[224];
                        if (rcv_host_only_stat_p && !view_editable_self_p) {
                            snprintf(tooltip_buf, sizeof(tooltip_buf),
                                     "Read-only: viewing another player, and stat checkboxes are set to Host Only.");
                        } else if (rcv_host_only_stat_p) {
                            snprintf(tooltip_buf, sizeof(tooltip_buf),
                                     "Read-only: stat checkboxes are set to Host Only.");
                        } else if (settings->network_mode == NETWORK_RECEIVER) {
                            snprintf(tooltip_buf, sizeof(tooltip_buf),
                                     "Read-only: viewing another player. Select your own name to edit.");
                        } else {
                            snprintf(tooltip_buf, sizeof(tooltip_buf),
                                     "Read-only: viewing another player. Select 'All Players' or your own name to edit.");
                        }
                        ImGui::SetTooltip("%s", tooltip_buf);
                    }

                    // Hoisted out of the click test below so the sweep can reuse the exact same
                    // permission answer instead of a second copy that could drift.
                    bool rcv_in_lobby = (settings->network_mode == NETWORK_RECEIVER &&
                                         g_coop_ctx && coop_net_get_state(g_coop_ctx) == COOP_NET_CONNECTED);
                    bool rcv_can_send_p = rcv_in_lobby &&
                                          (settings->coop_stat_checkbox == COOP_STAT_CHECKBOX_ANY_PLAYER ||
                                           viewing_own_uuid_p);

                    // Offer this box to a completion sweep only when a real click on it would do
                    // something: on screen, interactive, and not blocked by a co-op rule. Not gated on
                    // the cursor reveal radius, which follows the mouse and would shrink the sweep.
                    // A sweep already under way keeps registering while the cursor sits over another
                    // window, so releasing there still applies what the rectangle covered.
                    if (rect_on_screen(checkbox_rect_parent.Min, checkbox_rect_parent.Max, io.DisplaySize) &&
                        (!t->map_interactions_blocked || s_sweep_rect_active) &&
                        !t->is_visual_layout_editing &&
                        view_editable_self_p && !(rcv_in_lobby && !rcv_can_send_p)) {
                        sweep_register_target(SWEEP_TARGET_STAT_PARENT, checkbox_rect_parent.Min,
                                              checkbox_rect_parent.Max, cat, nullptr, cat->is_manually_completed);
                    }

                    // Deactivating left click when in visual editing mode
                    // Co-op: Receivers respect stat checkbox permission
                    if (!t->map_interactions_blocked && is_hovered_parent &&
                        ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !t->
                        is_visual_layout_editing && view_editable_self_p) {
                        if (rcv_in_lobby && !rcv_can_send_p) {
                            // Host-only mode + not viewing own UUID: clicking disabled for receivers
                        } else if (rcv_can_send_p) {
                            // Any-player mode (or self-view under host-only): send toggle request to host (parent stat)
                            CoopCustomGoalModMsg mod = {};
                            snprintf(mod.goal_root_name, sizeof(mod.goal_root_name), "%s", cat->root_name);
                            mod.parent_root_name[0] = '\0';
                            mod.action = COOP_MOD_TOGGLE;
                            snprintf(mod.source_uuid, sizeof(mod.source_uuid), "%s", settings->local_player.uuid);
                            coop_net_send_custom_goal_mod(g_coop_ctx, &mod);
                            tracker_apply_mod_to_view(t, &mod);
                            tracker_pending_mod_register(mod.parent_root_name,
                                                         mod.goal_root_name, 2000);
                        } else if (settings->network_mode == NETWORK_HOST &&
                                   g_coop_ctx &&
                                   coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING) {
                            CoopCustomGoalModMsg mod = {};
                            snprintf(mod.goal_root_name, sizeof(mod.goal_root_name), "%s", cat->root_name);
                            mod.parent_root_name[0] = '\0';
                            mod.action = COOP_MOD_TOGGLE;
                            snprintf(mod.source_uuid, sizeof(mod.source_uuid), "%s", settings->local_player.uuid);
                            tracker_apply_mod_to_view(t, &mod);
                            tracker_queue_host_mod(&mod);
                        } else {
                            // Singleplayer: toggle locally
                            cat->is_manually_completed = !cat->is_manually_completed;

                            // For a "simple stat" the template hides a single criterion
                            // behind the parent (criteria_count == 1); parent and that
                            // child share one stat_progress_override entry. Without
                            // mirroring the toggle onto the child, unticking the parent
                            // leaves child->is_manually_completed = true, so child->done
                            // stays true, completed_criteria_count == criteria_count, and
                            // the parent's background still renders as complete.
                            if (cat->criteria_count == 1 && cat->criteria[0]) {
                                cat->criteria[0]->is_manually_completed = cat->is_manually_completed;
                            }

                            // Recalculate children FIRST so completed_criteria_count is correct
                            for (int j = 0; j < cat->criteria_count; ++j) {
                                TrackableItem *crit = cat->criteria[j];
                                bool crit_naturally_done = (crit->goal > 0 && crit->progress >= crit->goal);
                                crit->done = cat->is_manually_completed || crit->is_manually_completed ||
                                             crit_naturally_done;
                            }
                            cat->completed_criteria_count = 0;
                            for (int k = 0; k < cat->criteria_count; ++k) {
                                if (cat->criteria[k]->done) cat->completed_criteria_count++;
                            }

                            // Now calculate parent done based on updated children
                            bool all_children_done = (
                                cat->criteria_count > 0 && cat->completed_criteria_count >= cat->criteria_count);
                            cat->done = cat->is_manually_completed || all_children_done;

                            SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
                            settings_save(settings, t->template_data, SAVE_CONTEXT_ALL);
                            SDL_SetAtomicInt(&g_coop_broadcast_needed, 1);
                            SDL_SetAtomicInt(&g_game_data_changed, 1);
                        }
                    }
                } // End if (is_stat_section) for parent checkbox
            } // End if (is_visible_on_screen)
        } // End loop through categories for this pass
    }; // End of render_pass lambda

    // Execute render passes
    render_pass(false); // Render simple items first
    render_pass(true); // Render complex items second

    // Update vertical position for the next section
    current_y += row_max_height;
}

/**
 * @brief Renders a section of items that are simple TrackableItems (e.g., Unlocks).
 */
static void render_simple_item_section(Tracker *t, const AppSettings *settings, float &current_y, TrackableItem **items,
                                       int count, const char *section_title) {
    PROFILE_SCOPE(section_title);
    // LOD Thresholds
    const float LOD_TEXT_MAIN_THRESHOLD = settings->lod_text_main_threshold; // Hide Main Name
    const float LOD_TEXT_SUB_THRESHOLD = settings->lod_text_sub_threshold; // Hide Progress Text

    // Pre-calculate line heights once per frame (Optimization)
    const float main_text_line_height = settings->tracker_font_size;
    const float sub_text_line_height = settings->tracker_sub_font_size;

    // --- Pre-computation and Filtering for Counters ---
    int total_visible_count = 0;
    int completed_count = 0;

    for (int i = 0; i < count; ++i) {
        TrackableItem *item = items[i];
        if (!item) continue;

        // Determine completion status (simple boolean 'done')
        bool is_item_considered_complete = item->done;

        // Determine visibility based on hiding mode
        bool should_hide_based_on_mode = false;
        should_hide_based_on_mode = tracker_should_hide_by_mode(settings, item->is_hidden, is_item_considered_complete);

        // Apply Search Filter for counting (unlocks default to Row 2, forced to Row 3 via in_3rd_row)
        bool matches_search = item_matches_search(item, t->search_buffer, item->in_3rd_row ? 3 : 2, 'u')
                              || s_linked_top.count(item->root_name);

        // Count items only if they are not hidden by mode AND match the search
        if (!should_hide_based_on_mode && matches_search) {
            total_visible_count++;
            if (is_item_considered_complete) {
                completed_count++;
            }
        }
    }
    // --- End of Counter Calculation ---


    // --- Section Rendering ---

    // Check if *anything* should be rendered based on search + hiding
    bool section_has_renderable_content = false;
    for (int i = 0; i < count; ++i) {
        TrackableItem *item = items[i];
        if (!item) continue;

        bool should_hide_render = false;
        should_hide_render = tracker_should_hide_by_mode(settings, item->is_hidden, item->done);

        // Combine hiding and search filter
        if (!should_hide_render && (item_matches_search(item, t->search_buffer, item->in_3rd_row ? 3 : 2, 'u')
                                    || s_linked_top.count(item->root_name))) {
            section_has_renderable_content = true;
            break; // Found at least one item to render
        }
    }

    if (!section_has_renderable_content) return; // Hide section if no items match filters


    ImGuiIO &io = ImGui::GetIO();

    // Use locked width if layout is locked
    float wrapping_width = t->layout_locked ? t->locked_layout_width : (io.DisplaySize.x / t->zoom_level);


    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    ImU32 text_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                settings->text_color.a);
    ImU32 text_color_faded = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                      ADVANCELY_FADED_ALPHA);
    float scale_factor; // Declare scale_factor here

    // Call separator with calculated counts (sub-counts are -1)
    if (!settings->use_manual_layout) {
        // Only if not in manual mode
        render_section_separator(t, settings, current_y, section_title, text_color,
                                 completed_count, total_visible_count, -1, -1);
    }


    // --- Calculate Uniform Item Width (based on items that will be rendered) ---
    // This calculation remains the same regardless of zoom to maintain consistent spacing logic
    float uniform_item_width = 0.0f;
    const float horizontal_spacing = 8.0f; // Define the default spacing

    // Check if custom width is enabled for THIS Section (Unlocks)
    TrackerSection section_id = SECTION_UNLOCKS;
    if (settings->tracker_section_custom_width_enabled[section_id]) {
        // Use fixed width from settings
        uniform_item_width = settings->tracker_section_custom_item_width[section_id];
        if (uniform_item_width < 96.0f) uniform_item_width = 96.0f;
    } else {
        // Dynamic Width
        for (int i = 0; i < count; i++) {
            TrackableItem *item = items[i];
            if (!item) continue;

            // Apply rendering hiding logic
            bool should_hide_width = false;
            should_hide_width = tracker_should_hide_by_mode(settings, item->is_hidden, item->done);

            // Apply search filter
            bool matches_search_width = item_matches_search(item, t->search_buffer, item->in_3rd_row ? 3 : 2, 'u')
                                        || s_linked_top.count(item->root_name);

            // Only consider items that will actually be rendered for width calculation
            if (!should_hide_width && matches_search_width) {
                // Calculate width needed for text
                float item_name_w = tracker_cached_name_width(item->display_name, item->cached_name_w,
                                                              item->cached_name_w_font,
                                                              settings->tracker_font_size, t->tracker_font->LegacySize);
                uniform_item_width = fmaxf(uniform_item_width, fmaxf(96.0f, item_name_w));
            }
        }
        // Add default spacing ONLY in dynamic mode, 8 pixels
        uniform_item_width += horizontal_spacing;
    }

    // --- GLOBAL HYBRID SHIFT ---
    float padding = 50.0f;
    float wrap_limit = wrapping_width - padding;
    if (settings->use_manual_layout) {
        padding = get_global_safe_x(t);

        // Auto-layout items start to the right of the manual block, so the wrap limit has to be
        // measured from that start. Otherwise they collapse into a single column.
        wrap_limit = padding + fmaxf(wrapping_width - 100.0f, uniform_item_width);
    }
    float current_x = padding, row_max_height = 0.0f;

    // Adjust vertical spacing
    const float vertical_spacing = settings->tracker_vertical_spacing; // Changed from 16.0f

    // --- Rendering Loop ---
    for (int i = 0; i < count; i++) {
        TrackableItem *item = items[i];
        if (!item) continue;

        // Apply rendering hiding logic
        bool should_hide_render = false;
        should_hide_render = tracker_should_hide_by_mode(settings, item->is_hidden, item->done);

        // Apply search filter
        bool matches_search_render = item_matches_search(item, t->search_buffer, item->in_3rd_row ? 3 : 2, 'u')
                                     || s_linked_top.count(item->root_name);

        // Skip rendering if hidden or doesn't match search
        if (should_hide_render || !matches_search_render) {
            continue;
        }


        // --- Item Height and Layout (OPTIMIZED) ---
        // Construct progress text to determine if it exists, without calculating size yet
        char progress_text[32] = "";
        bool has_progress_text = false;
        if (item->goal > 0 && !item_progress_hidden(item)) {
            snprintf(progress_text, sizeof(progress_text), "(%d / %d)", item->progress, item->goal);
            has_progress_text = true;
        }
        // For infinite counters, always show the running counter so users can see
        // their progress even when the goal is manually marked complete.
        else if (item->goal == -1) {
            snprintf(progress_text, sizeof(progress_text), "(%d)", item->progress);
            has_progress_text = true;
        }

        // Calculate height using Math: Icon bg (96) + main text height + padding (4) + [progress text height + padding (4)]
        bool item_name_empty = item->display_name[0] == '\0';
        float item_height = 96.0f + (item_name_empty ? 0.0f : main_text_line_height) + 4.0f;
        if (has_progress_text) {
            item_height += sub_text_line_height + 4.0f;
        }

        // Skip auto-layout items that are fully hidden in manual layout
        if (settings->use_manual_layout && !item->icon_pos.is_set &&
            item->icon_pos.is_hidden_in_layout && item->text_pos.is_hidden_in_layout &&
            (!has_progress_text || item->progress_pos.is_hidden_in_layout) &&
            tracker_layout_hiding_active(settings, item->done)) {
            continue;
        }

        float item_x = current_x;
        float item_y = current_y;

        if (settings->use_manual_layout && item->icon_pos.is_set) {
            ImVec2 anchor_off = get_anchor_offset(item->icon_pos.anchor, 96.0f, 96.0f);
            item_x = item->icon_pos.x + anchor_off.x;
            item_y = item->icon_pos.y + anchor_off.y;
        } else {
            // Procedural Auto-Layout Wrapping
            if (current_x > padding && (current_x + uniform_item_width) > wrap_limit) {
                current_x = padding;
                current_y += row_max_height;
                row_max_height = 0.0f;
                item_x = current_x;
                item_y = current_y;
            }
            // Update procedural layout cursors
            current_x += uniform_item_width;
            row_max_height = fmaxf(row_max_height, item_height + vertical_spacing);
        }

        ImVec2 screen_pos = ImVec2((item_x * t->zoom_level) + t->camera_offset.x,
                                   (item_y * t->zoom_level) + t->camera_offset.y);

        // --- Culling Logic ---
        ImVec2 item_size_on_screen = ImVec2(uniform_item_width * t->zoom_level, item_height * t->zoom_level);
        bool is_visible_on_screen = !(screen_pos.x > io.DisplaySize.x || (screen_pos.x + item_size_on_screen.x) < 0 ||
                                      screen_pos.y > io.DisplaySize.y || (screen_pos.y + item_size_on_screen.y) < 0);

        // Disable coarse parent culling in manual layout so detached text/criteria don't vanish
        if (settings->use_manual_layout) {
            is_visible_on_screen = true;
        }


        // Per-position hiding for manual layout
        bool item_layout_hiding_active = tracker_layout_hiding_active(settings, item->done);
        bool hide_item_icon_in_layout = settings->use_manual_layout && item->icon_pos.is_hidden_in_layout &&
                                        item_layout_hiding_active;
        bool hide_item_text_in_layout = settings->use_manual_layout && item->text_pos.is_hidden_in_layout &&
                                        item_layout_hiding_active;
        bool hide_item_progress_in_layout = settings->use_manual_layout && item->progress_pos.is_hidden_in_layout &&
                                            item_layout_hiding_active;

        // --- Rendering Core Logic ---
        if (is_visible_on_screen) {
            // --- Calculate Text Sizes for Centering (only measure if the text will be drawn) ---
            bool show_item_text = (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) && !hide_item_text_in_layout;
            // The progress keeps showing when the name is hidden: it moves up into the name's place.
            bool show_item_progress = (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) && has_progress_text &&
                                      !hide_item_progress_in_layout && (t->zoom_level > LOD_TEXT_SUB_THRESHOLD);
            ImVec2 text_size = ImVec2(0, 0);
            if (show_item_text && !item_name_empty) {
                SET_FONT_SCALE(settings->tracker_font_size, t->tracker_font->LegacySize);
                text_size = ImGui::CalcTextSize(item->display_name);
                RESET_FONT_SCALE();
            }

            ImVec2 progress_text_size = ImVec2(0, 0);
            if (show_item_progress) {
                SET_FONT_SCALE(settings->tracker_sub_font_size, t->tracker_font->LegacySize);
                progress_text_size = ImGui::CalcTextSize(progress_text);
                RESET_FONT_SCALE();
            }

            ImVec2 bg_size = ImVec2(96.0f, 96.0f);

            // Select texture *pair* and render
            SDL_Texture *static_bg = item->done ? t->adv_bg_done : t->adv_bg;
            AnimatedTexture *anim_bg = item->done ? t->adv_bg_done_anim : t->adv_bg_anim;

            SDL_Texture *texture_to_draw = static_bg;
            if (anim_bg && anim_bg->frame_count > 0) {
                // Standard GIF Frame Selection Logic
                if (anim_bg->delays && anim_bg->total_duration > 0) {
                    Uint32 current_ticks = SDL_GetTicks();
                    Uint32 elapsed_time = current_ticks % anim_bg->total_duration;
                    int current_frame = 0;
                    Uint32 time_sum = 0;
                    for (int frame_idx = 0; frame_idx < anim_bg->frame_count; ++frame_idx) {
                        time_sum += anim_bg->delays[frame_idx];
                        if (elapsed_time < time_sum) {
                            current_frame = frame_idx;
                            break;
                        }
                    }
                    texture_to_draw = anim_bg->frames[current_frame];
                } else {
                    texture_to_draw = anim_bg->frames[0];
                }
            }

            // Render Background
            int unlock_icon_vtx = draw_list->VtxBuffer.Size;
            ImVec2 bg_max = ImVec2(screen_pos.x + bg_size.x * t->zoom_level,
                                   screen_pos.y + bg_size.y * t->zoom_level);
            if (!hide_item_icon_in_layout && texture_to_draw && rect_on_screen(screen_pos, bg_max, io.DisplaySize))
                draw_list->AddImage((void *) texture_to_draw, screen_pos, bg_max);

            // Render Icon (Animated or Static)
            // --- Start GIF Frame Selection Logic ---
            if (item->anim_texture && item->anim_texture->frame_count > 0) {
                if (item->anim_texture->delays && item->anim_texture->total_duration > 0) {
                    Uint32 current_ticks = SDL_GetTicks();
                    Uint32 elapsed_time = current_ticks % item->anim_texture->total_duration;
                    int current_frame = 0;
                    Uint32 time_sum = 0;
                    for (int frame_idx = 0; frame_idx < item->anim_texture->frame_count; ++frame_idx) {
                        time_sum += item->anim_texture->delays[frame_idx];
                        if (elapsed_time < time_sum) {
                            current_frame = frame_idx;
                            break;
                        }
                    }
                    texture_to_draw = item->anim_texture->frames[current_frame];
                } else {
                    // Fallback if no timing info
                    texture_to_draw = item->anim_texture->frames[0];
                }
            } else if (item->texture) {
                // Static texture
                texture_to_draw = item->texture;
            }
            // --- End GIF Frame Selection Logic ---

            if (texture_to_draw) {
                // --- Start Icon Scaling and Centering Logic (64x64 box) ---
                float tex_w = 0.0f, tex_h = 0.0f;
                SDL_GetTextureSize(texture_to_draw, &tex_w, &tex_h);
                ImVec2 target_box_size = ImVec2(settings->adv_icon_size * t->zoom_level,
                                                settings->adv_icon_size * t->zoom_level);
                // Target box size on screen
                float scale_factor = 1.0f;
                if (tex_w > 0 && tex_h > 0) {
                    // Avoid division by zero
                    scale_factor = fminf(target_box_size.x / tex_w, target_box_size.y / tex_h);
                }
                ImVec2 scaled_size = ImVec2(tex_w * scale_factor, tex_h * scale_factor); // Scaled size on screen
                ImVec2 box_p_min = ImVec2(screen_pos.x + settings->adv_icon_offset_x * t->zoom_level,
                                          screen_pos.y + settings->adv_icon_offset_y * t->zoom_level);
                // 16.0f to CENTER the icons
                // Top-left of 64x64 box on screen
                ImVec2 icon_padding = ImVec2((target_box_size.x - scaled_size.x) * 0.5f,
                                             (target_box_size.y - scaled_size.y) * 0.5f); // Padding within the box
                ImVec2 p_min = ImVec2(box_p_min.x + icon_padding.x, box_p_min.y + icon_padding.y);
                // Final top-left for drawing
                ImVec2 p_max = ImVec2(p_min.x + scaled_size.x, p_min.y + scaled_size.y);
                // Final bottom-right for drawing
                if (!hide_item_icon_in_layout && rect_on_screen(p_min, p_max, io.DisplaySize))
                    draw_list->AddImage((void *) texture_to_draw, p_min, p_max);
                // --- End Icon Scaling and Centering Logic ---
            }
            if (tracker_vle_fades_element(t, item->icon_pos))
                tracker_fade_vertices_since(draw_list, unlock_icon_vtx, VLE_HIDDEN_ELEMENT_ALPHA);

            // --- VISUAL LAYOUT DRAGGING (ICON) ---
            char drag_id[256];
            snprintf(drag_id, sizeof(drag_id), "drag_unlock_icon_%s", item->root_name);
            handle_visual_layout_dragging(t, drag_id, screen_pos,
                                          ImVec2(bg_size.x * t->zoom_level, bg_size.y * t->zoom_level),
                                          item->icon_pos, "Unlock", item->display_name, "Icon",
                                          item->root_name);
            // Nothing is drawn here when the manual layout hides the icon, so nothing to explain.
            if (!hide_item_icon_in_layout) {
                tracker_show_goal_description(t, screen_pos, bg_max, 'u', item->root_name);
            }

            // Render Text
            // LOD: Check if zoom level is sufficient for text
            bool unlock_text_lod = t->zoom_level > LOD_TEXT_MAIN_THRESHOLD;
            bool draw_unlock_text = unlock_text_lod && !hide_item_text_in_layout;
            bool unlock_name_takes_line = tracker_name_takes_line(item->display_name, hide_item_text_in_layout);
            if (unlock_text_lod || tracker_layout_capture_active(t)) {
                float main_text_size = settings->tracker_font_size;
                float sub_font_size = settings->tracker_sub_font_size;
                ImU32 current_text_color = tracker_is_faded_by_mode(settings, item->done)
                                               ? text_color_faded
                                               : text_color; // Fade if done

                // --- TEXT CENTERING AND POSITIONING ---
                float text_x_center = screen_pos.x + (bg_size.x * t->zoom_level) * 0.5f;
                float text_y_pos = screen_pos.y + bg_size.y * t->zoom_level + (4.0f * t->zoom_level);
                float auto_text_x_center = text_x_center;
                float auto_text_y = text_y_pos;

                if (settings->use_manual_layout && item->text_pos.is_set) {
                    ImVec2 text_anchor_off = get_anchor_offset(item->text_pos.anchor, text_size.x, text_size.y);
                    text_x_center = ((item->text_pos.x + text_anchor_off.x) * t->zoom_level) + t->camera_offset.x + (
                                        text_size.x * t->zoom_level) * 0.5f;
                    text_y_pos = ((item->text_pos.y + text_anchor_off.y) * t->zoom_level) + t->camera_offset.y;
                }

                // Draw Main Name (centered)
                ImVec2 unlock_text_pos = ImVec2(text_x_center - (text_size.x * t->zoom_level) * 0.5f, text_y_pos);
                ImVec2 unlock_text_screen_size = ImVec2(text_size.x * t->zoom_level, text_size.y * t->zoom_level);

                if (!draw_unlock_text || item_name_empty) {
                    if (tracker_layout_capture_active(t))
                        record_auto_layout_rect(t, item->text_pos, unlock_text_pos, unlock_text_screen_size);
                } else {
                    if (text_reveal_ok(unlock_text_pos,
                                       ImVec2(unlock_text_pos.x + text_size.x * t->zoom_level,
                                              unlock_text_pos.y + text_size.y * t->zoom_level),
                                       reveal_anchor(settings, item->text_pos, ANCHOR_TOP_CENTER), io.DisplaySize,
                                       settings, t)) {
                        int unlock_text_vtx = draw_list->VtxBuffer.Size;
                        draw_list->AddText(nullptr, main_text_size * t->zoom_level,
                                           unlock_text_pos, current_text_color, item->display_name);
                        if (tracker_vle_fades_element(t, item->text_pos))
                            tracker_fade_vertices_since(draw_list, unlock_text_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                    }

                    // --- VISUAL LAYOUT DRAGGING (TEXT) ---
                    snprintf(drag_id, sizeof(drag_id), "drag_unlock_text_%s", item->root_name);
                    handle_visual_layout_dragging(t, drag_id, unlock_text_pos, unlock_text_screen_size,
                                                  item->text_pos, "Unlock", item->display_name, "Text",
                                                  item->root_name, nullptr, nullptr, &item->icon_pos);
                    tracker_show_goal_description(t, unlock_text_pos,
                                                  ImVec2(unlock_text_pos.x + unlock_text_screen_size.x,
                                                         unlock_text_pos.y + unlock_text_screen_size.y),
                                                  'u', item->root_name);
                }

                if (unlock_text_lod) {
                    // Draw Progress Text below main name (if applicable, centered)
                    if (has_progress_text && !hide_item_progress_in_layout) {
                        text_y_pos = (unlock_name_takes_line ? text_y_pos : auto_text_y) +
                                     tracker_name_line_advance(unlock_name_takes_line, text_size.y, t->zoom_level);

                        // LOD: Hide progress text if zoomed out
                        if (t->zoom_level > LOD_TEXT_SUB_THRESHOLD) {
                            ImVec2 unlock_prog_pos = ImVec2(
                                (unlock_name_takes_line ? text_x_center : auto_text_x_center) -
                                (progress_text_size.x * t->zoom_level) * 0.5f,
                                text_y_pos);
                            if (text_reveal_ok(unlock_prog_pos,
                                               ImVec2(unlock_prog_pos.x + progress_text_size.x * t->zoom_level,
                                                      unlock_prog_pos.y + progress_text_size.y * t->zoom_level),
                                               ANCHOR_TOP_CENTER, io.DisplaySize, settings, t)) {
                                int unlock_prog_vtx = draw_list->VtxBuffer.Size;
                                draw_list->AddText(nullptr, sub_font_size * t->zoom_level,
                                                   unlock_prog_pos, current_text_color, progress_text);
                                if (tracker_vle_fades_element(t, item->progress_pos))
                                    tracker_fade_vertices_since(draw_list, unlock_prog_vtx,
                                                                VLE_HIDDEN_ELEMENT_ALPHA);
                            }
                        }
                    }
                }
            }
            // NO Checkboxes rendered here
        } // End if (is_visible_on_screen)
    }
    // --- End Rendering Loop ---

    // Update vertical position for the next section
    current_y += row_max_height;
}

// Typing a custom goal counter's value: a click on the progress text only records the goal, the box
// itself is drawn once per frame by render_custom_goal_value_popup().
static char s_cg_value_edit_root[192] = "";
static bool s_cg_value_edit_open_requested = false;
static int s_cg_value_edit_value = 0;

// Same gates as the counter hotkeys. In a co-op lobby the value also has to be your own: "All Players"
// shows everyone's counts added up, so a typed number there has no single owner.
static bool custom_goal_value_typable(const Tracker *t, const AppSettings *settings, const TrackableItem *item) {
    if (!t || !settings || !item || item->goal == 0 || t->is_visual_layout_editing) return false;
    if (!tracker_view_editable_by_self(t, settings)) return false;
    if (settings->network_mode == NETWORK_SINGLEPLAYER) return true;
    bool in_lobby = g_coop_ctx && coop_net_get_state(g_coop_ctx) != COOP_NET_IDLE;
    return !in_lobby || tracker_view_is_own_uuid(t, settings);
}

static void custom_goal_value_click(Tracker *t, const AppSettings *settings, const TrackableItem *item,
                                    ImVec2 rect_min, ImVec2 rect_size) {
    if (t->map_interactions_blocked || !custom_goal_value_typable(t, settings, item)) return;
    ImVec2 rect_max = ImVec2(rect_min.x + rect_size.x, rect_min.y + rect_size.y);
    if (!ImGui::IsMouseHoveringRect(rect_min, rect_max)) return;
    ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        char tooltip_buf[128];
        snprintf(tooltip_buf, sizeof(tooltip_buf), "Click to type a new value.");
        ImGui::SetTooltip("%s", tooltip_buf);
    }

    // A press that started elsewhere, or one that turned into a sweep, is not a click on the value.
    ImVec2 press_pos = ImGui::GetIO().MouseClickedPos[ImGuiMouseButton_Left];
    bool pressed_here = press_pos.x >= rect_min.x && press_pos.x <= rect_max.x &&
                        press_pos.y >= rect_min.y && press_pos.y <= rect_max.y;
    if (pressed_here && ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
        !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left)) {
        snprintf(s_cg_value_edit_root, sizeof(s_cg_value_edit_root), "%s", item->root_name);
        s_cg_value_edit_value = item->progress;
        s_cg_value_edit_open_requested = true;
    }
}

static void render_custom_goal_value_popup(Tracker *t, AppSettings *settings) {
    if (s_cg_value_edit_open_requested) {
        ImGui::OpenPopup("custom_goal_value_popup");
        s_cg_value_edit_open_requested = false;
    }
    if (!ImGui::BeginPopup("custom_goal_value_popup")) return;

    TrackableItem *item = nullptr;
    for (int i = 0; t->template_data && i < t->template_data->custom_goal_count; i++) {
        TrackableItem *cg = t->template_data->custom_goals[i];
        if (cg && strcmp(cg->root_name, s_cg_value_edit_root) == 0) {
            item = cg;
            break;
        }
    }
    // The goal can disappear (template reload) or become read-only (co-op view switch) while open.
    if (!item || !custom_goal_value_typable(t, settings, item)) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    if (t->tracker_font && t->tracker_font->LegacySize > 0.0f) {
        ImGui::SetWindowFontScale(settings->tracker_ui_font_size / t->tracker_font->LegacySize);
    }

    ImGui::TextUnformatted(item->display_name[0] != '\0' ? item->display_name : item->root_name);

    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(ImGui::CalcTextSize("0000000000").x);
    ImGui::InputInt("##cg_value", &s_cg_value_edit_value, 0, 0);
    bool apply = ImGui::IsItemDeactivated() &&
                 (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter));
    if (item->goal > 0) {
        ImGui::SameLine();
        ImGui::Text("/ %d", item->goal);
    }

    if (ImGui::Button("Set")) apply = true;
    if (ImGui::IsItemHovered()) {
        char tooltip_buf[128];
        snprintf(tooltip_buf, sizeof(tooltip_buf),
                 "Set this goal's value to the number above.\n"
                 "You can also press 'ENTER'.");
        ImGui::SetTooltip("%s", tooltip_buf);
    }
    ImGui::SameLine();
    bool cancel = ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    if (ImGui::IsItemHovered()) {
        char tooltip_buf[128];
        snprintf(tooltip_buf, sizeof(tooltip_buf),
                 "Close without changing the value.\n"
                 "You can also press 'ESCAPE'.");
        ImGui::SetTooltip("%s", tooltip_buf);
    }

    if (apply) {
        hotkey_apply_counter_action(t, settings, s_cg_value_edit_root, COOP_MOD_SET_VALUE, s_cg_value_edit_value);
        ImGui::CloseCurrentPopup();
    } else if (cancel) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

/**
 * @brief Renders the Custom Goals section with interactive checkboxes.
 * Calculates and displays completion counters based on visibility settings.
 */
static void render_custom_goals_section(Tracker *t, const AppSettings *settings, float &current_y,
                                        const char *section_title) {
    PROFILE_SCOPE(section_title);
    // LOD Thresholds
    const float LOD_TEXT_SUB_THRESHOLD = settings->lod_text_sub_threshold; // Hide Progress Text
    const float LOD_TEXT_MAIN_THRESHOLD = settings->lod_text_main_threshold; // Hide Main Name & Checkboxes

    // Pre-calculate line heights once per frame (Optimization)
    const float main_text_line_height = settings->tracker_font_size;
    const float sub_text_line_height = settings->tracker_sub_font_size;

    int count = t->template_data->custom_goal_count;

    // --- Pre-computation and Filtering for Counters ---
    int total_visible_count = 0;
    int completed_count = 0;

    for (int i = 0; i < count; ++i) {
        TrackableItem *item = t->template_data->custom_goals[i];
        if (!item) continue;

        // Determine completion status (simple boolean 'done')
        bool is_item_considered_complete = item->done;

        // Determine visibility based on hiding mode
        bool should_hide_based_on_mode = false;
        should_hide_based_on_mode = tracker_should_hide_by_mode(settings, item->is_hidden, is_item_considered_complete);

        // Apply Search Filter for counting (custom goals default to Row 3, forced to Row 2 via in_2nd_row)
        bool matches_search = item_matches_search(item, t->search_buffer, item->in_2nd_row ? 2 : 3, 'c')
                              || s_linked_top.count(item->root_name);

        // Count items only if they are not hidden by mode AND match the search
        if (!should_hide_based_on_mode && matches_search) {
            total_visible_count++;
            if (is_item_considered_complete) {
                completed_count++;
            }
        }
    }
    // --- End of Counter Calculation ---


    // --- Section Rendering ---

    // Check if *anything* should be rendered based on search + hiding
    bool section_has_renderable_content = false;
    for (int i = 0; i < count; ++i) {
        TrackableItem *item = t->template_data->custom_goals[i];
        if (!item) continue;

        bool should_hide_render = false;
        should_hide_render = tracker_should_hide_by_mode(settings, item->is_hidden, item->done);

        // Combine hiding and search filter
        if (!should_hide_render && (item_matches_search(item, t->search_buffer, item->in_2nd_row ? 2 : 3, 'c')
                                    || s_linked_top.count(item->root_name))) {
            section_has_renderable_content = true;
            break; // Found at least one item to render
        }
    }

    if (!section_has_renderable_content) return; // Hide section if no items match filters


    ImGuiIO &io = ImGui::GetIO();

    // Use locked width if layout is locked
    float wrapping_width = t->layout_locked ? t->locked_layout_width : (io.DisplaySize.x / t->zoom_level);


    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    ImU32 text_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                settings->text_color.a);
    ImU32 text_color_faded = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                      ADVANCELY_FADED_ALPHA); // Faded text color

    // Define checkbox colors from settings
    ImU32 checkmark_color = text_color;
    ImU32 checkbox_fill_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                         ADVANCELY_FADED_ALPHA);
    ImU32 checkbox_hover_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                          (int)fminf(255.0f, ADVANCELY_FADED_ALPHA + 60));
    float scale_factor; // Declare scale_factor here

    // Call separator with calculated counts (sub-counts are -1)
    if (!settings->use_manual_layout) {
        // Only if not in manual mode
        render_section_separator(t, settings, current_y, section_title, text_color,
                                 completed_count, total_visible_count, -1, -1);
    }


    // --- Calculate Uniform Item Width (based on items that will be rendered) ---
    // IMPORTANT: Width calculation logic must remain consistent regardless of LOD.
    float uniform_item_width = 0.0f;
    const float horizontal_spacing = 8.0f; // Define the default spacing

    // Check if custom width is enabled for THIS section (Custom)
    TrackerSection section_id = SECTION_CUSTOM;
    if (settings->tracker_section_custom_width_enabled[section_id]) {
        // Use fixed width from settings
        uniform_item_width = settings->tracker_section_custom_item_width[section_id];
        if (uniform_item_width < 96.0f) uniform_item_width = 96.0f;
    } else {
        // Dynamic width
        for (int i = 0; i < count; i++) {
            TrackableItem *item = t->template_data->custom_goals[i];
            if (!item) continue;

            // Apply rendering hiding logic
            bool should_hide_width = false;
            should_hide_width = tracker_should_hide_by_mode(settings, item->is_hidden, item->done);

            // Apply search filter
            bool matches_search_width = item_matches_search(item, t->search_buffer, item->in_2nd_row ? 2 : 3, 'c')
                                        || s_linked_top.count(item->root_name);

            // Only consider items that will actually be rendered for width calculation
            if (!should_hide_width && matches_search_width) {
                // Calculate width needed for text + progress text if applicable
                float text_width = tracker_cached_name_width(item->display_name, item->cached_name_w,
                                                             item->cached_name_w_font,
                                                             settings->tracker_font_size, t->tracker_font->LegacySize);

                char progress_text_width_calc[32] = "";
                if (item->goal > 0 && !item_progress_hidden(item)) {
                    snprintf(progress_text_width_calc, sizeof(progress_text_width_calc), "(%d / %d)", item->progress,
                             item->goal);
                } else if (item->goal == -1) {
                    snprintf(progress_text_width_calc, sizeof(progress_text_width_calc), "(%d)", item->progress);
                }

                // Scale for progress text width calculation
                float progress_width = tracker_cached_text_width(progress_text_width_calc, item->cached_prog_text,
                                                                 (int) sizeof(item->cached_prog_text),
                                                                 item->cached_prog_w, item->cached_prog_font,
                                                                 settings->tracker_sub_font_size,
                                                                 t->tracker_font->LegacySize);

                // The required width is the max of the main text width and the progress text width (as they are on separate lines)
                float required_text_width = fmaxf(text_width, progress_width);
                // Ensure minimum width accommodates the 96px background
                uniform_item_width = fmaxf(uniform_item_width, fmaxf(96.0f, required_text_width));
            }
        }
        // Add default spacing ONLY in dynamic mode, 8 pixels
        uniform_item_width += horizontal_spacing;
    }
    // --- End of Width Calculation ---

    // --- GLOBAL HYBRID SHIFT ---
    float padding = 50.0f;
    float wrap_limit = wrapping_width - padding;
    if (settings->use_manual_layout) {
        padding = get_global_safe_x(t);

        // Auto-layout items start to the right of the manual block, so the wrap limit has to be
        // measured from that start. Otherwise they collapse into a single column.
        wrap_limit = padding + fmaxf(wrapping_width - 100.0f, uniform_item_width);
    }
    float current_x = padding, row_max_height = 0.0f;

    // Adjust vertical spacing
    const float vertical_spacing = settings->tracker_vertical_spacing; // Changed from 16.0f


    // --- Rendering Loop ---
    for (int i = 0; i < count; i++) {
        TrackableItem *item = t->template_data->custom_goals[i];
        if (!item) continue;

        // Apply rendering hiding logic
        bool should_hide_render = false;
        should_hide_render = tracker_should_hide_by_mode(settings, item->is_hidden, item->done);

        // Apply search filter
        bool matches_search_render = item_matches_search(item, t->search_buffer, item->in_2nd_row ? 2 : 3, 'c')
                                     || s_linked_top.count(item->root_name);

        // Skip rendering if hidden or doesn't match search
        if (should_hide_render || !matches_search_render) {
            continue;
        }


        // --- Item Height and Layout (OPTIMIZED) ---
        // Construct progress text string to determine if it exists
        char progress_text[32] = "";
        bool has_progress_text = false;
        if (item->goal > 0 && !item_progress_hidden(item)) {
            snprintf(progress_text, sizeof(progress_text), "(%d / %d)", item->progress, item->goal);
            has_progress_text = true;
        } else if (item->goal == -1) {
            // Keep the running counter visible even when the goal is manually
            // marked complete so progress remains readable.
            snprintf(progress_text, sizeof(progress_text), "(%d)", item->progress);
            has_progress_text = true;
        }

        // Calculate height using Math: Icon bg (96) + main text height + padding (4) + [progress text height + padding (4)]
        bool item_name_empty = item->display_name[0] == '\0';
        float item_height = 96.0f + (item_name_empty ? 0.0f : main_text_line_height) + 4.0f;
        if (has_progress_text) {
            item_height += sub_text_line_height + 4.0f;
        }

        // Skip auto-layout items that are fully hidden in manual layout
        if (settings->use_manual_layout && !item->icon_pos.is_set &&
            item->icon_pos.is_hidden_in_layout && item->text_pos.is_hidden_in_layout &&
            (!has_progress_text || item->progress_pos.is_hidden_in_layout) &&
            tracker_layout_hiding_active(settings, item->done)) {
            continue;
        }

        float item_x = current_x;
        float item_y = current_y;

        if (settings->use_manual_layout && item->icon_pos.is_set) {
            ImVec2 anchor_off = get_anchor_offset(item->icon_pos.anchor, 96.0f, 96.0f);
            item_x = item->icon_pos.x + anchor_off.x;
            item_y = item->icon_pos.y + anchor_off.y;
        } else {
            // Procedural Auto-Layout Wrapping
            if (current_x > padding && (current_x + uniform_item_width) > wrap_limit) {
                current_x = padding;
                current_y += row_max_height;
                row_max_height = 0.0f;
                item_x = current_x;
                item_y = current_y;
            }
            // Update procedural layout cursors
            current_x += uniform_item_width;
            row_max_height = fmaxf(row_max_height, item_height + vertical_spacing);
        }

        ImVec2 screen_pos = ImVec2((item_x * t->zoom_level) + t->camera_offset.x,
                                   (item_y * t->zoom_level) + t->camera_offset.y);

        // --- Culling Logic ---
        ImVec2 item_size_on_screen = ImVec2(uniform_item_width * t->zoom_level, item_height * t->zoom_level);
        bool is_visible_on_screen = !(screen_pos.x > io.DisplaySize.x || (screen_pos.x + item_size_on_screen.x) < 0 ||
                                      screen_pos.y > io.DisplaySize.y || (screen_pos.y + item_size_on_screen.y) < 0);

        // Disable coarse parent culling in manual layout so detached text/criteria don't vanish
        if (settings->use_manual_layout) {
            is_visible_on_screen = true;
        }


        // Per-position hiding for manual layout
        bool item_layout_hiding_active = tracker_layout_hiding_active(settings, item->done);
        bool hide_item_icon_in_layout = settings->use_manual_layout && item->icon_pos.is_hidden_in_layout &&
                                        item_layout_hiding_active;
        bool hide_item_text_in_layout = settings->use_manual_layout && item->text_pos.is_hidden_in_layout &&
                                        item_layout_hiding_active;
        bool hide_item_progress_in_layout = settings->use_manual_layout && item->progress_pos.is_hidden_in_layout &&
                                            item_layout_hiding_active;

        // --- Rendering Core Logic ---
        if (is_visible_on_screen) {
            // --- Calculate Text Sizes for Centering (only measure if the text will be drawn) ---
            bool show_item_text = (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) && !hide_item_text_in_layout;
            // The progress keeps showing when the name is hidden: it moves up into the name's place.
            bool show_item_progress = (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) && has_progress_text &&
                                      !hide_item_progress_in_layout && (t->zoom_level > LOD_TEXT_SUB_THRESHOLD);
            ImVec2 text_size = ImVec2(0, 0);
            if (show_item_text && !item_name_empty) {
                SET_FONT_SCALE(settings->tracker_font_size, t->tracker_font->LegacySize);
                text_size = ImGui::CalcTextSize(item->display_name);
                RESET_FONT_SCALE();
            }

            ImVec2 progress_text_size = ImVec2(0, 0);
            if (show_item_progress) {
                SET_FONT_SCALE(settings->tracker_sub_font_size, t->tracker_font->LegacySize);
                progress_text_size = ImGui::CalcTextSize(progress_text);
                RESET_FONT_SCALE();
            }

            ImVec2 bg_size = ImVec2(96.0f, 96.0f);

            // Select texture *pair* and render
            SDL_Texture *static_bg = t->adv_bg;
            AnimatedTexture *anim_bg = t->adv_bg_anim;

            if (item->done) {
                static_bg = t->adv_bg_done;
                anim_bg = t->adv_bg_done_anim;
            } else if ((item->goal > 0 || item->goal == -1) && item->progress > 0) {
                static_bg = t->adv_bg_half_done;
                anim_bg = t->adv_bg_half_done_anim;
            }

            SDL_Texture *texture_to_draw = static_bg;
            if (anim_bg && anim_bg->frame_count > 0) {
                // Standard GIF Frame Selection Logic
                if (anim_bg->delays && anim_bg->total_duration > 0) {
                    Uint32 current_ticks = SDL_GetTicks();
                    Uint32 elapsed_time = current_ticks % anim_bg->total_duration;
                    int current_frame = 0;
                    Uint32 time_sum = 0;
                    for (int frame_idx = 0; frame_idx < anim_bg->frame_count; ++frame_idx) {
                        time_sum += anim_bg->delays[frame_idx];
                        if (elapsed_time < time_sum) {
                            current_frame = frame_idx;
                            break;
                        }
                    }
                    texture_to_draw = anim_bg->frames[current_frame];
                } else {
                    texture_to_draw = anim_bg->frames[0];
                }
            }

            // Render Background (Always Visible)
            bool fade_cg_icon = tracker_vle_fades_element(t, item->icon_pos);
            int cg_icon_vtx = draw_list->VtxBuffer.Size;
            ImVec2 bg_max = ImVec2(screen_pos.x + bg_size.x * t->zoom_level,
                                   screen_pos.y + bg_size.y * t->zoom_level);
            if (!hide_item_icon_in_layout && texture_to_draw && rect_on_screen(screen_pos, bg_max, io.DisplaySize))
                draw_list->AddImage((void *) texture_to_draw, screen_pos, bg_max);

            // Render Icon (Animated or Static) - Always Visible (Detailed)
            // --- Start GIF Frame Selection Logic ---
            if (item->anim_texture && item->anim_texture->frame_count > 0) {
                if (item->anim_texture->delays && item->anim_texture->total_duration > 0) {
                    Uint32 current_ticks = SDL_GetTicks();
                    Uint32 elapsed_time = current_ticks % item->anim_texture->total_duration;
                    int current_frame = 0;
                    Uint32 time_sum = 0;
                    for (int frame_idx = 0; frame_idx < item->anim_texture->frame_count; ++frame_idx) {
                        time_sum += item->anim_texture->delays[frame_idx];
                        if (elapsed_time < time_sum) {
                            current_frame = frame_idx;
                            break;
                        }
                    }
                    texture_to_draw = item->anim_texture->frames[current_frame];
                } else {
                    // Fallback if no timing info
                    texture_to_draw = item->anim_texture->frames[0];
                }
            } else if (item->texture) {
                // Static texture
                texture_to_draw = item->texture;
            }
            // --- End GIF Frame Selection Logic ---

            if (texture_to_draw) {
                // --- Start Icon Scaling and Centering Logic (64x64 box) ---
                float tex_w = 0.0f, tex_h = 0.0f;
                SDL_GetTextureSize(texture_to_draw, &tex_w, &tex_h);
                ImVec2 target_box_size = ImVec2(settings->adv_icon_size * t->zoom_level,
                                                settings->adv_icon_size * t->zoom_level);
                // Target box size on screen
                float scale_factor = 1.0f;
                if (tex_w > 0 && tex_h > 0) {
                    // Avoid division by zero
                    scale_factor = fminf(target_box_size.x / tex_w, target_box_size.y / tex_h);
                }
                ImVec2 scaled_size = ImVec2(tex_w * scale_factor, tex_h * scale_factor); // Scaled size on screen
                ImVec2 box_p_min = ImVec2(screen_pos.x + settings->adv_icon_offset_x * t->zoom_level,
                                          screen_pos.y + settings->adv_icon_offset_y * t->zoom_level);
                // 16.0f to CENTER the icons
                // Top-left of 64x64 box on screen
                ImVec2 icon_padding = ImVec2((target_box_size.x - scaled_size.x) * 0.5f,
                                             (target_box_size.y - scaled_size.y) * 0.5f); // Padding within the box
                ImVec2 p_min = ImVec2(box_p_min.x + icon_padding.x, box_p_min.y + icon_padding.y);
                // Final top-left for drawing
                ImVec2 p_max = ImVec2(p_min.x + scaled_size.x, p_min.y + scaled_size.y);
                // Final bottom-right for drawing
                if (!hide_item_icon_in_layout && rect_on_screen(p_min, p_max, io.DisplaySize))
                    draw_list->AddImage((void *) texture_to_draw, p_min, p_max);
                // --- End Icon Scaling and Centering Logic ---
            }
            if (fade_cg_icon) tracker_fade_vertices_since(draw_list, cg_icon_vtx, VLE_HIDDEN_ELEMENT_ALPHA);

            // --- VISUAL LAYOUT DRAGGING (ICON) ---
            char drag_id[256];
            snprintf(drag_id, sizeof(drag_id), "drag_cg_icon_%s", item->root_name);
            handle_visual_layout_dragging(t, drag_id, screen_pos,
                                          ImVec2(bg_size.x * t->zoom_level, bg_size.y * t->zoom_level),
                                          item->icon_pos, "Custom Goal", item->display_name, "Icon",
                                          item->root_name);
            // Nothing is drawn here when the manual layout hides the icon, so nothing to explain.
            if (!hide_item_icon_in_layout) {
                tracker_show_goal_description(t, screen_pos, bg_max, 'c', item->root_name);
            }

            // Coop: counter-value contributor face in bottom-right of the 96x96
            // background. Only meaningful for counter goals (goal != 0); pure
            // manual checkboxes (goal == 0) show their face under the checkbox.
            if (item->goal != 0 && item->custom_contributor_uuid[0] != '\0' &&
                settings->coop_show_contributor_faces &&
                t->selected_coop_player_idx == -1 && t->selected_coop_ghost_idx == -1 && !hide_item_icon_in_layout &&
                g_coop_ctx && coop_net_get_state(g_coop_ctx) != COOP_NET_IDLE &&
                t->zoom_level > settings->coop_face_lod_threshold) {
                CoopLobbyPlayer cg_lobby[COOP_MAX_LOBBY];
                int cg_lc = coop_net_get_lobby_players(g_coop_ctx, cg_lobby, COOP_MAX_LOBBY);
                AccountType cg_acc = ACCOUNT_ONLINE;
                for (int li = 0; li < cg_lc; li++) {
                    if (strcmp(cg_lobby[li].uuid, item->custom_contributor_uuid) == 0) {
                        cg_acc = cg_lobby[li].is_offline ? ACCOUNT_OFFLINE : ACCOUNT_ONLINE;
                        break;
                    }
                }
                SDL_Texture *cg_face = skin_cache_get_face(item->custom_contributor_uuid, cg_acc);
                if (cg_face) {
                    const float face_native = settings->coop_face_size;
                    const float face_pad = 4.0f;
                    float fx, fy;
                    switch (settings->coop_face_corner) {
                        case COOP_FACE_CORNER_TOP_RIGHT:
                            fx = bg_size.x - face_native - face_pad;
                            fy = face_pad;
                            break;
                        case COOP_FACE_CORNER_BOTTOM_LEFT:
                            fx = face_pad;
                            fy = bg_size.y - face_native - face_pad;
                            break;
                        case COOP_FACE_CORNER_BOTTOM_RIGHT:
                        default:
                            fx = bg_size.x - face_native - face_pad;
                            fy = bg_size.y - face_native - face_pad;
                            break;
                    }
                    ImVec2 face_min = ImVec2(screen_pos.x + fx * t->zoom_level,
                                             screen_pos.y + fy * t->zoom_level);
                    ImVec2 face_max = ImVec2(face_min.x + face_native * t->zoom_level,
                                             face_min.y + face_native * t->zoom_level);
                    if (rect_on_screen(face_min, face_max, io.DisplaySize))
                        draw_list->AddImage((void *) cg_face, face_min, face_max);
                }
            }

            // Render Text
            // LOD: Check if zoom level is sufficient for text
            bool cg_text_lod = t->zoom_level > LOD_TEXT_MAIN_THRESHOLD;
            bool draw_cg_text = cg_text_lod && !hide_item_text_in_layout;
            bool cg_name_takes_line = tracker_name_takes_line(item->display_name, hide_item_text_in_layout);
            bool capture_cg_layout = tracker_layout_capture_active(t);
            if (cg_text_lod || capture_cg_layout) {
                float main_text_size = settings->tracker_font_size;
                float sub_font_size = settings->tracker_sub_font_size;
                ImU32 current_text_color = tracker_is_faded_by_mode(settings, item->done)
                                               ? text_color_faded
                                               : text_color; // Fade if done

                // --- TEXT CENTERING AND POSITIONING ---
                float text_x_center = screen_pos.x + (bg_size.x * t->zoom_level) * 0.5f;
                float text_y_pos = screen_pos.y + bg_size.y * t->zoom_level + (4.0f * t->zoom_level);
                float auto_text_x_center = text_x_center;
                float auto_text_y = text_y_pos;

                if (settings->use_manual_layout && item->text_pos.is_set) {
                    ImVec2 text_anchor_off = get_anchor_offset(item->text_pos.anchor, text_size.x, text_size.y);
                    text_x_center = ((item->text_pos.x + text_anchor_off.x) * t->zoom_level) + t->camera_offset.x + (
                                        text_size.x * t->zoom_level) * 0.5f;
                    text_y_pos = ((item->text_pos.y + text_anchor_off.y) * t->zoom_level) + t->camera_offset.y;
                }

                // Draw Main Name (centered)
                ImVec2 cg_text_pos = ImVec2(text_x_center - (text_size.x * t->zoom_level) * 0.5f, text_y_pos);
                ImVec2 cg_text_screen_size = ImVec2(text_size.x * t->zoom_level, text_size.y * t->zoom_level);

                if (!draw_cg_text || item_name_empty) {
                    if (capture_cg_layout)
                        record_auto_layout_rect(t, item->text_pos, cg_text_pos, cg_text_screen_size);
                } else {
                    if (text_reveal_ok(cg_text_pos,
                                       ImVec2(cg_text_pos.x + text_size.x * t->zoom_level,
                                              cg_text_pos.y + text_size.y * t->zoom_level),
                                       reveal_anchor(settings, item->text_pos, ANCHOR_TOP_CENTER), io.DisplaySize,
                                       settings, t)) {
                        int cg_text_vtx = draw_list->VtxBuffer.Size;
                        draw_list->AddText(nullptr, main_text_size * t->zoom_level,
                                           cg_text_pos, current_text_color, item->display_name);
                        if (tracker_vle_fades_element(t, item->text_pos))
                            tracker_fade_vertices_since(draw_list, cg_text_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                    }

                    // --- VISUAL LAYOUT DRAGGING (TEXT) ---
                    snprintf(drag_id, sizeof(drag_id), "drag_cg_text_%s", item->root_name);
                    handle_visual_layout_dragging(t, drag_id, cg_text_pos, cg_text_screen_size,
                                                  item->text_pos, "Custom Goal", item->display_name, "Text",
                                                  item->root_name, nullptr, nullptr, &item->icon_pos);
                    tracker_show_goal_description(t, cg_text_pos,
                                                  ImVec2(cg_text_pos.x + cg_text_screen_size.x,
                                                         cg_text_pos.y + cg_text_screen_size.y),
                                                  'c', item->root_name);
                }

                // Draw Progress Text below main name (if applicable, centered)
                if (has_progress_text) {
                    float prog_x_center = cg_name_takes_line ? text_x_center : auto_text_x_center;
                    float prog_y = (cg_name_takes_line ? text_y_pos : auto_text_y) +
                                   tracker_name_line_advance(cg_name_takes_line, text_size.y, t->zoom_level);

                    // Apply manual progress_pos if set
                    if (settings->use_manual_layout && item->progress_pos.is_set) {
                        ImVec2 prog_anchor_off = get_anchor_offset(item->progress_pos.anchor, progress_text_size.x,
                                                                   progress_text_size.y);
                        prog_x_center = ((item->progress_pos.x + prog_anchor_off.x) * t->zoom_level) + t->camera_offset.
                                        x + (
                                            progress_text_size.x * t->zoom_level) * 0.5f;
                        prog_y = ((item->progress_pos.y + prog_anchor_off.y) * t->zoom_level) + t->camera_offset.y;
                    }

                    ImVec2 cg_prog_pos = ImVec2(prog_x_center - (progress_text_size.x * t->zoom_level) * 0.5f, prog_y);
                    ImVec2 cg_prog_screen_size = ImVec2(progress_text_size.x * t->zoom_level,
                                                        progress_text_size.y * t->zoom_level);
                    // LOD: Hide progress text if zoomed out
                    bool draw_cg_progress = cg_text_lod && !hide_item_progress_in_layout &&
                                            t->zoom_level > LOD_TEXT_SUB_THRESHOLD;

                    if (!draw_cg_progress) {
                        if (capture_cg_layout)
                            record_auto_layout_rect(t, item->progress_pos, cg_prog_pos, cg_prog_screen_size);
                    } else {
                        if (text_reveal_ok(cg_prog_pos,
                                           ImVec2(cg_prog_pos.x + progress_text_size.x * t->zoom_level,
                                                  cg_prog_pos.y + progress_text_size.y * t->zoom_level),
                                           reveal_anchor(settings, item->progress_pos, ANCHOR_TOP_CENTER),
                                           io.DisplaySize, settings, t)) {
                            int cg_prog_vtx = draw_list->VtxBuffer.Size;
                            draw_list->AddText(nullptr, sub_font_size * t->zoom_level,
                                               cg_prog_pos, current_text_color, progress_text);
                            if (tracker_vle_fades_element(t, item->progress_pos))
                                tracker_fade_vertices_since(draw_list, cg_prog_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                        }

                        // --- VISUAL LAYOUT DRAGGING (CG PROGRESS) ---
                        char prog_drag_id[256];
                        snprintf(prog_drag_id, sizeof(prog_drag_id), "drag_cg_prog_%s", item->root_name);
                        handle_visual_layout_dragging(t, prog_drag_id, cg_prog_pos, cg_prog_screen_size,
                                                      item->progress_pos, "Custom Goal", item->display_name, "Progress",
                                                      item->root_name, nullptr, nullptr,
                                                      tracker_progress_hierarchy_parent(
                                                          cg_name_takes_line, item->icon_pos,
                                                          item->text_pos));
                        // --------------------------------------------

                        custom_goal_value_click(t, settings, item, cg_prog_pos, cg_prog_screen_size);
                    }
                }
            }

            // --- Checkbox logic for manual override ---
            // Allow override for simple toggles (goal <= 0) OR infinite counters (goal == -1)
            bool can_be_overridden = (item->goal <= 0 || item->goal == -1);

            // LOD: Hide Checkbox if zoomed out too far (tied to MAIN text)
            if (can_be_overridden && !hide_item_icon_in_layout && t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) {
                ImVec2 check_pos = ImVec2(screen_pos.x + 4 * t->zoom_level, screen_pos.y + 4 * t->zoom_level);
                // Top-right corner
                ImVec2 check_size = ImVec2(20 * t->zoom_level, 20 * t->zoom_level);
                ImRect checkbox_rect(check_pos, ImVec2(check_pos.x + check_size.x, check_pos.y + check_size.y));

                bool is_hovered = ImGui::IsMouseHoveringRect(checkbox_rect.Min, checkbox_rect.Max);
                bool cg_cb_visible = rect_on_screen(checkbox_rect.Min, checkbox_rect.Max, io.DisplaySize) &&
                                     rect_in_reveal_radius(checkbox_rect.Min, checkbox_rect.Max,
                                                           settings->checkbox_reveal_enabled &&
                                                           !t->is_visual_layout_editing,
                                                           reveal_radius_screen_px(settings, t));

                // Coop: face under the manual-completion checkbox when a single
                // player ticked it. Drawn before the semi-transparent fill so the
                // checkbox tint blends over the face.
                if (item->is_manually_completed &&
                    item->manual_completer_uuid[0] != '\0' &&
                    settings->coop_show_contributor_faces &&
                    t->selected_coop_player_idx == -1 && t->selected_coop_ghost_idx == -1 &&
                    g_coop_ctx && coop_net_get_state(g_coop_ctx) != COOP_NET_IDLE) {
                    CoopLobbyPlayer cg_mc_lobby[COOP_MAX_LOBBY];
                    int cg_mc_lc = coop_net_get_lobby_players(g_coop_ctx, cg_mc_lobby, COOP_MAX_LOBBY);
                    AccountType cg_mc_acc = ACCOUNT_ONLINE;
                    for (int li = 0; li < cg_mc_lc; li++) {
                        if (strcmp(cg_mc_lobby[li].uuid, item->manual_completer_uuid) == 0) {
                            cg_mc_acc = cg_mc_lobby[li].is_offline ? ACCOUNT_OFFLINE : ACCOUNT_ONLINE;
                            break;
                        }
                    }
                    SDL_Texture *cg_mc_tex = skin_cache_get_face(item->manual_completer_uuid, cg_mc_acc);
                    if (cg_mc_tex && cg_cb_visible) {
                        draw_list->AddImage((void *) cg_mc_tex, checkbox_rect.Min, checkbox_rect.Max);
                    }
                }

                // No hover highlight while in the visual layout editor: the checkbox can't be ticked there.
                ImU32 check_fill_color = (is_hovered && !t->is_visual_layout_editing)
                                             ? checkbox_hover_color
                                             : checkbox_fill_color;
                if (cg_cb_visible) {
                    int cg_cb_vtx = draw_list->VtxBuffer.Size;
                    float cb_round = t->is_visual_layout_editing ? 0.0f : 3.0f * t->zoom_level;
                    draw_list->AddRectFilled(checkbox_rect.Min, checkbox_rect.Max, check_fill_color, cb_round);
                    if (!t->is_visual_layout_editing) {
                        draw_list->AddRect(checkbox_rect.Min, checkbox_rect.Max, text_color, cb_round);
                    }

                    if (item->is_manually_completed && !t->is_visual_layout_editing) {
                        // Draw checkmark only when manually completed; auto-completion via linked goals does not place it
                        ImVec2 p1 = ImVec2(check_pos.x + 5 * t->zoom_level, check_pos.y + 10 * t->zoom_level);
                        ImVec2 p2 = ImVec2(check_pos.x + 9 * t->zoom_level, check_pos.y + 15 * t->zoom_level);
                        ImVec2 p3 = ImVec2(check_pos.x + 15 * t->zoom_level, check_pos.y + 6 * t->zoom_level);
                        draw_list->AddLine(p1, p2, checkmark_color, 2.0f * t->zoom_level);
                        draw_list->AddLine(p2, p3, checkmark_color, 2.0f * t->zoom_level);
                    }
                    if (fade_cg_icon) tracker_fade_vertices_since(draw_list, cg_cb_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                }

                // Handle click interaction
                // Deactivating when in visual layout editor mode
                // Co-op: Receivers respect custom goal permission
                // Co-op: Show tooltip for host-only custom goals
                bool rcv_in_lobby = (settings->network_mode == NETWORK_RECEIVER &&
                                     g_coop_ctx && coop_net_get_state(g_coop_ctx) == COOP_NET_CONNECTED);
                bool view_editable_self_cg = tracker_view_editable_by_self(t, settings);
                bool viewing_own_uuid_cg = tracker_view_is_own_uuid(t, settings);
                bool rcv_host_only_cg = (settings->network_mode == NETWORK_RECEIVER &&
                                         settings->coop_custom_goal_mode == COOP_CUSTOM_HOST_ONLY &&
                                         !viewing_own_uuid_cg);
                if (is_hovered && (rcv_host_only_cg || !view_editable_self_cg)) {
                    char tooltip_buf[224];
                    if (rcv_host_only_cg && !view_editable_self_cg) {
                        snprintf(tooltip_buf, sizeof(tooltip_buf),
                                 "Read-only: viewing another player, and custom goals are set to Host Only.");
                    } else if (rcv_host_only_cg) {
                        snprintf(tooltip_buf, sizeof(tooltip_buf),
                                 "Read-only: custom goals are set to Host Only.");
                    } else if (settings->network_mode == NETWORK_RECEIVER) {
                        // Receiver viewing another player (but goals not host-only): still read-only,
                        // but don't suggest 'All Players' because host-only logic may still apply there.
                        snprintf(tooltip_buf, sizeof(tooltip_buf),
                                 "Read-only: viewing another player. Select your own name to edit.");
                    } else {
                        snprintf(tooltip_buf, sizeof(tooltip_buf),
                                 "Read-only: viewing another player. Select 'All Players' or your own name to edit.");
                    }
                    ImGui::SetTooltip("%s", tooltip_buf);
                }

                // Hoisted out of the click test below so the sweep can reuse the exact same
                // permission answer instead of a second copy that could drift.
                bool rcv_can_send_cg = rcv_in_lobby &&
                                       (settings->coop_custom_goal_mode == COOP_CUSTOM_ANY_PLAYER ||
                                        viewing_own_uuid_cg);

                // Offer this box to a completion sweep only when a real click on it would do
                // something: on screen, interactive, and not blocked by a co-op rule. Not gated on
                // the cursor reveal radius, which follows the mouse and would shrink the sweep.
                // A sweep already under way keeps registering while the cursor sits over another
                // window, so releasing there still applies what the rectangle covered.
                if (rect_on_screen(checkbox_rect.Min, checkbox_rect.Max, io.DisplaySize) &&
                    (!t->map_interactions_blocked || s_sweep_rect_active) &&
                    !t->is_visual_layout_editing &&
                    view_editable_self_cg && !(rcv_in_lobby && !rcv_can_send_cg)) {
                    sweep_register_target(SWEEP_TARGET_CUSTOM_GOAL, checkbox_rect.Min, checkbox_rect.Max,
                                          nullptr, item, item->is_manually_completed);
                }

                if (!t->map_interactions_blocked && is_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                    !t->is_visual_layout_editing && view_editable_self_cg) {
                    if (rcv_in_lobby && !rcv_can_send_cg) {
                        // Host-only mode + not viewing own UUID: clicking disabled for receivers
                    } else if (rcv_can_send_cg) {
                        // Any-player mode (or self-view under host-only): send toggle request to host
                        CoopCustomGoalModMsg mod = {};
                        snprintf(mod.goal_root_name, sizeof(mod.goal_root_name), "%s", item->root_name);
                        mod.parent_root_name[0] = '\0';
                        mod.action = COOP_MOD_TOGGLE;
                        snprintf(mod.source_uuid, sizeof(mod.source_uuid), "%s", settings->local_player.uuid);
                        coop_net_send_custom_goal_mod(g_coop_ctx, &mod);
                        tracker_apply_mod_to_view(t, &mod);
                        tracker_pending_mod_register(mod.parent_root_name,
                                                     mod.goal_root_name, 2000);
                    } else if (settings->network_mode == NETWORK_HOST &&
                               g_coop_ctx &&
                               coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING) {
                        CoopCustomGoalModMsg mod = {};
                        snprintf(mod.goal_root_name, sizeof(mod.goal_root_name), "%s", item->root_name);
                        mod.parent_root_name[0] = '\0';
                        mod.action = COOP_MOD_TOGGLE;
                        snprintf(mod.source_uuid, sizeof(mod.source_uuid), "%s", settings->local_player.uuid);
                        tracker_apply_mod_to_view(t, &mod);
                        tracker_queue_host_mod(&mod);
                    } else {
                        // Singleplayer: toggle locally
                        item->is_manually_completed = !item->is_manually_completed;
                        if (item->is_manually_completed) {
                            item->done = true;
                        } else {
                            item->done = (item->linked_goal_count > 0 &&
                                          check_linked_goals_satisfied(t->template_data, item->linked_goals,
                                                                       item->linked_goal_count,
                                                                       item->linked_goal_mode));
                        }
                        // For goal == -1 (infinite counter), keep the running counter
                        // independent of the checkbox toggle. Simple toggles (goal == 0/1)
                        // still mirror progress to done so they round-trip through the
                        // legacy boolean schema.
                        if (item->goal != -1) {
                            item->progress = item->done ? 1 : 0;
                        }
                        SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
                        settings_save(settings, t->template_data, SAVE_CONTEXT_ALL);
                        SDL_SetAtomicInt(&g_coop_broadcast_needed, 1);
                        SDL_SetAtomicInt(&g_game_data_changed, 1);
                    }
                }
            } // End if (can_be_overridden && visible)
        } // End if (is_visible_on_screen)
    }
    // --- End Rendering Loop ---

    // Update vertical position for the next section
    current_y += row_max_height;
}

/**
 * @brief Renders the Counter Goals section.
 * Displays big icon, display name, and progress (completed/total) with bg textures based on state.
 */
static void render_counter_goals_section(Tracker *t, const AppSettings *settings, float &current_y,
                                         const char *section_title) {
    PROFILE_SCOPE(section_title);
    const float LOD_TEXT_SUB_THRESHOLD = settings->lod_text_sub_threshold;
    const float LOD_TEXT_MAIN_THRESHOLD = settings->lod_text_main_threshold;

    const float main_text_line_height = settings->tracker_font_size;
    const float sub_text_line_height = settings->tracker_sub_font_size;
    float scale_factor = 1.0f;

    int count = t->template_data->counter_goal_count;

    // --- Pre-computation ---
    int total_visible_count = 0;
    int completed_count = 0;

    for (int i = 0; i < count; ++i) {
        CounterGoal *goal = t->template_data->counter_goals[i];
        if (!goal) continue;

        bool should_hide_based_on_mode = false;
        should_hide_based_on_mode = tracker_should_hide_by_mode(settings, goal->is_hidden, goal->done);

        bool matches_search = counter_matches_search(goal, t->search_buffer)
                              || s_linked_top.count(goal->root_name);
        if (!should_hide_based_on_mode && matches_search) {
            total_visible_count++;
            if (goal->done) completed_count++;
        }
    }

    // Check if section has renderable content
    bool section_has_renderable_content = false;
    for (int i = 0; i < count; ++i) {
        CounterGoal *goal = t->template_data->counter_goals[i];
        if (!goal) continue;

        bool should_hide_render = false;
        should_hide_render = tracker_should_hide_by_mode(settings, goal->is_hidden, goal->done);

        if (!should_hide_render && (counter_matches_search(goal, t->search_buffer)
                                    || s_linked_top.count(goal->root_name))) {
            section_has_renderable_content = true;
            break;
        }
    }

    if (!section_has_renderable_content) return;

    ImGuiIO &io = ImGui::GetIO();
    float wrapping_width = t->layout_locked ? t->locked_layout_width : (io.DisplaySize.x / t->zoom_level);

    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    ImU32 text_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                settings->text_color.a);
    ImU32 text_color_faded = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                      ADVANCELY_FADED_ALPHA);

    if (!settings->use_manual_layout) {
        render_section_separator(t, settings, current_y, section_title, text_color,
                                 completed_count, total_visible_count, -1, -1);
    }

    // --- Width Calculation ---
    float uniform_item_width = 0.0f;
    const float horizontal_spacing = 8.0f;

    TrackerSection section_id = SECTION_COUNTERS;
    if (settings->tracker_section_custom_width_enabled[section_id]) {
        uniform_item_width = settings->tracker_section_custom_item_width[section_id];
        if (uniform_item_width < 96.0f) uniform_item_width = 96.0f;
    } else {
        for (int i = 0; i < count; i++) {
            CounterGoal *goal = t->template_data->counter_goals[i];
            if (!goal) continue;

            bool should_hide_width = false;
            should_hide_width = tracker_should_hide_by_mode(settings, goal->is_hidden, goal->done);
            if (should_hide_width || !(counter_matches_search(goal, t->search_buffer)
                                       || s_linked_top.count(goal->root_name)))
                continue;

            float text_width = tracker_cached_name_width(goal->display_name, goal->cached_name_w,
                                                         goal->cached_name_w_font,
                                                         settings->tracker_font_size, t->tracker_font->LegacySize);

            char progress_text_calc[32];
            snprintf(progress_text_calc, sizeof(progress_text_calc), "(%d / %d)",
                     goal->completed_count, goal->linked_goal_count);
            float progress_width = tracker_cached_text_width(progress_text_calc, goal->cached_prog_text,
                                                             (int) sizeof(goal->cached_prog_text), goal->cached_prog_w,
                                                             goal->cached_prog_font,
                                                             settings->tracker_sub_font_size,
                                                             t->tracker_font->LegacySize);

            float required_text_width = fmaxf(text_width, progress_width);
            uniform_item_width = fmaxf(uniform_item_width, fmaxf(96.0f, required_text_width));
        }
        uniform_item_width += horizontal_spacing;
    }

    // --- Layout ---
    float padding = 50.0f;
    float wrap_limit = wrapping_width - padding;
    if (settings->use_manual_layout) {
        padding = get_global_safe_x(t);

        // Auto-layout items start to the right of the manual block, so the wrap limit has to be
        // measured from that start. Otherwise they collapse into a single column.
        wrap_limit = padding + fmaxf(wrapping_width - 100.0f, uniform_item_width);
    }
    float current_x = padding, row_max_height = 0.0f;
    const float vertical_spacing = settings->tracker_vertical_spacing;

    // --- Rendering Loop ---
    for (int i = 0; i < count; i++) {
        CounterGoal *goal = t->template_data->counter_goals[i];
        if (!goal) continue;

        bool should_hide_render = false;
        should_hide_render = tracker_should_hide_by_mode(settings, goal->is_hidden, goal->done);
        if (should_hide_render || !(counter_matches_search(goal, t->search_buffer)
                                    || s_linked_top.count(goal->root_name)))
            continue;

        // Progress text
        char progress_text[32];
        snprintf(progress_text, sizeof(progress_text), "(%d / %d)",
                 goal->completed_count, goal->linked_goal_count);

        bool goal_name_empty = goal->display_name[0] == '\0';
        float item_height = 96.0f + (goal_name_empty ? 0.0f : main_text_line_height) + 4.0f +
                            sub_text_line_height + 4.0f;

        // Skip auto-layout items that are fully hidden in manual layout
        bool goal_layout_hiding_active = tracker_layout_hiding_active(settings, goal->done);
        if (settings->use_manual_layout && !goal->icon_pos.is_set &&
            goal->icon_pos.is_hidden_in_layout && goal->text_pos.is_hidden_in_layout &&
            goal->progress_pos.is_hidden_in_layout && goal_layout_hiding_active) {
            continue;
        }

        float item_x = current_x;
        float item_y = current_y;

        if (settings->use_manual_layout && goal->icon_pos.is_set) {
            ImVec2 anchor_off = get_anchor_offset(goal->icon_pos.anchor, 96.0f, 96.0f);
            item_x = goal->icon_pos.x + anchor_off.x;
            item_y = goal->icon_pos.y + anchor_off.y;
        } else {
            if (current_x > padding && (current_x + uniform_item_width) > wrap_limit) {
                current_x = padding;
                current_y += row_max_height;
                row_max_height = 0.0f;
                item_x = current_x;
                item_y = current_y;
            }
            current_x += uniform_item_width;
            row_max_height = fmaxf(row_max_height, item_height + vertical_spacing);
        }

        ImVec2 screen_pos = ImVec2((item_x * t->zoom_level) + t->camera_offset.x,
                                   (item_y * t->zoom_level) + t->camera_offset.y);

        ImVec2 item_size_on_screen = ImVec2(uniform_item_width * t->zoom_level, item_height * t->zoom_level);
        bool is_visible_on_screen = !(screen_pos.x > io.DisplaySize.x || (screen_pos.x + item_size_on_screen.x) < 0 ||
                                      screen_pos.y > io.DisplaySize.y || (screen_pos.y + item_size_on_screen.y) < 0);
        if (settings->use_manual_layout) is_visible_on_screen = true;

        // Per-position hiding for manual layout (multi-stage goals)
        bool hide_goal_icon_in_layout = settings->use_manual_layout && goal->icon_pos.is_hidden_in_layout &&
                                        goal_layout_hiding_active;
        bool hide_goal_text_in_layout = settings->use_manual_layout && goal->text_pos.is_hidden_in_layout &&
                                        goal_layout_hiding_active;
        bool hide_goal_progress_in_layout = settings->use_manual_layout && goal->progress_pos.is_hidden_in_layout &&
                                            goal_layout_hiding_active;

        if (is_visible_on_screen) {
            bool show_goal_text = (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) && !hide_goal_text_in_layout;
            // The progress keeps showing when the name is hidden: it moves up into the name's place.
            bool show_goal_progress = (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) && !hide_goal_progress_in_layout &&
                                      (t->zoom_level > LOD_TEXT_SUB_THRESHOLD);
            ImVec2 text_size = ImVec2(0, 0);
            if (show_goal_text && !goal_name_empty) {
                SET_FONT_SCALE(settings->tracker_font_size, t->tracker_font->LegacySize);
                text_size = ImGui::CalcTextSize(goal->display_name);
                RESET_FONT_SCALE();
            }

            ImVec2 progress_text_size = ImVec2(0, 0);
            if (show_goal_progress) {
                SET_FONT_SCALE(settings->tracker_sub_font_size, t->tracker_font->LegacySize);
                progress_text_size = ImGui::CalcTextSize(progress_text);
                RESET_FONT_SCALE();
            }

            ImVec2 bg_size = ImVec2(96.0f, 96.0f);

            // Select background texture based on completion state:
            // - Default (no progress): adv_bg
            // - Partially done (some linked goals completed): adv_bg_half_done
            // - Fully done (all linked goals completed): adv_bg_done
            SDL_Texture *static_bg = t->adv_bg;
            AnimatedTexture *anim_bg = t->adv_bg_anim;

            if (goal->done) {
                static_bg = t->adv_bg_done;
                anim_bg = t->adv_bg_done_anim;
            } else if (goal->completed_count > 0) {
                static_bg = t->adv_bg_half_done;
                anim_bg = t->adv_bg_half_done_anim;
            }

            SDL_Texture *texture_to_draw = static_bg;
            if (anim_bg && anim_bg->frame_count > 0) {
                if (anim_bg->delays && anim_bg->total_duration > 0) {
                    Uint32 current_ticks = SDL_GetTicks();
                    Uint32 elapsed_time = current_ticks % anim_bg->total_duration;
                    int current_frame = 0;
                    Uint32 time_sum = 0;
                    for (int frame_idx = 0; frame_idx < anim_bg->frame_count; ++frame_idx) {
                        time_sum += anim_bg->delays[frame_idx];
                        if (elapsed_time < time_sum) {
                            current_frame = frame_idx;
                            break;
                        }
                    }
                    texture_to_draw = anim_bg->frames[current_frame];
                } else {
                    texture_to_draw = anim_bg->frames[0];
                }
            }

            // Render Background
            int counter_icon_vtx = draw_list->VtxBuffer.Size;
            ImVec2 bg_max = ImVec2(screen_pos.x + bg_size.x * t->zoom_level,
                                   screen_pos.y + bg_size.y * t->zoom_level);
            if (!hide_goal_icon_in_layout && texture_to_draw && rect_on_screen(screen_pos, bg_max, io.DisplaySize))
                draw_list->AddImage((void *) texture_to_draw, screen_pos, bg_max);

            // Render Icon (Animated or Static)
            SDL_Texture *icon_texture = nullptr;
            if (goal->anim_texture && goal->anim_texture->frame_count > 0) {
                if (goal->anim_texture->delays && goal->anim_texture->total_duration > 0) {
                    Uint32 current_ticks = SDL_GetTicks();
                    Uint32 elapsed_time = current_ticks % goal->anim_texture->total_duration;
                    int current_frame = 0;
                    Uint32 time_sum = 0;
                    for (int frame_idx = 0; frame_idx < goal->anim_texture->frame_count; ++frame_idx) {
                        time_sum += goal->anim_texture->delays[frame_idx];
                        if (elapsed_time < time_sum) {
                            current_frame = frame_idx;
                            break;
                        }
                    }
                    icon_texture = goal->anim_texture->frames[current_frame];
                } else {
                    icon_texture = goal->anim_texture->frames[0];
                }
            } else if (goal->texture) {
                icon_texture = goal->texture;
            }

            if (icon_texture) {
                float tex_w = 0.0f, tex_h = 0.0f;
                SDL_GetTextureSize(icon_texture, &tex_w, &tex_h);
                ImVec2 target_box_size = ImVec2(settings->adv_icon_size * t->zoom_level,
                                                settings->adv_icon_size * t->zoom_level);
                float scale_factor = 1.0f;
                if (tex_w > 0 && tex_h > 0) {
                    scale_factor = fminf(target_box_size.x / tex_w, target_box_size.y / tex_h);
                }
                ImVec2 scaled_size = ImVec2(tex_w * scale_factor, tex_h * scale_factor);
                ImVec2 box_p_min = ImVec2(screen_pos.x + settings->adv_icon_offset_x * t->zoom_level,
                                          screen_pos.y + settings->adv_icon_offset_y * t->zoom_level);
                ImVec2 icon_padding = ImVec2((target_box_size.x - scaled_size.x) * 0.5f,
                                             (target_box_size.y - scaled_size.y) * 0.5f);
                ImVec2 p_min = ImVec2(box_p_min.x + icon_padding.x, box_p_min.y + icon_padding.y);
                ImVec2 p_max = ImVec2(p_min.x + scaled_size.x, p_min.y + scaled_size.y);
                if (!hide_goal_icon_in_layout && rect_on_screen(p_min, p_max, io.DisplaySize))
                    draw_list->AddImage((void *) icon_texture, p_min, p_max);
            }
            if (tracker_vle_fades_element(t, goal->icon_pos))
                tracker_fade_vertices_since(draw_list, counter_icon_vtx, VLE_HIDDEN_ELEMENT_ALPHA);

            // --- VISUAL LAYOUT DRAGGING (ICON) ---
            char drag_id[256];
            snprintf(drag_id, sizeof(drag_id), "drag_counter_icon_%s", goal->root_name);
            handle_visual_layout_dragging(t, drag_id, screen_pos,
                                          ImVec2(bg_size.x * t->zoom_level, bg_size.y * t->zoom_level),
                                          goal->icon_pos, "Counter", goal->display_name, "Icon",
                                          goal->root_name);
            // Nothing is drawn here when the manual layout hides the icon, so nothing to explain.
            if (!hide_goal_icon_in_layout) {
                tracker_show_goal_description(t, screen_pos, bg_max, 'n', goal->root_name);
            }

            // Render Text
            bool counter_text_lod = t->zoom_level > LOD_TEXT_MAIN_THRESHOLD;
            bool draw_counter_text = counter_text_lod && !hide_goal_text_in_layout;
            bool counter_name_takes_line = tracker_name_takes_line(goal->display_name, hide_goal_text_in_layout);
            bool capture_counter_layout = tracker_layout_capture_active(t);
            if (counter_text_lod || capture_counter_layout) {
                float main_text_size = settings->tracker_font_size;
                float sub_font_size = settings->tracker_sub_font_size;
                ImU32 current_text_color = tracker_is_faded_by_mode(settings, goal->done)
                                               ? text_color_faded
                                               : text_color;

                float text_x_center = screen_pos.x + (bg_size.x * t->zoom_level) * 0.5f;
                float text_y_pos = screen_pos.y + bg_size.y * t->zoom_level + (4.0f * t->zoom_level);
                float auto_text_x_center = text_x_center;
                float auto_text_y = text_y_pos;

                if (settings->use_manual_layout && goal->text_pos.is_set) {
                    ImVec2 text_anchor_off = get_anchor_offset(goal->text_pos.anchor, text_size.x, text_size.y);
                    text_x_center = ((goal->text_pos.x + text_anchor_off.x) * t->zoom_level) + t->camera_offset.x + (
                                        text_size.x * t->zoom_level) * 0.5f;
                    text_y_pos = ((goal->text_pos.y + text_anchor_off.y) * t->zoom_level) + t->camera_offset.y;
                }

                // Draw Main Name (centered)
                ImVec2 counter_text_pos = ImVec2(text_x_center - (text_size.x * t->zoom_level) * 0.5f, text_y_pos);
                ImVec2 counter_text_screen_size = ImVec2(text_size.x * t->zoom_level, text_size.y * t->zoom_level);

                if (!draw_counter_text || goal_name_empty) {
                    if (capture_counter_layout)
                        record_auto_layout_rect(t, goal->text_pos, counter_text_pos, counter_text_screen_size);
                } else {
                    if (text_reveal_ok(counter_text_pos,
                                       ImVec2(counter_text_pos.x + text_size.x * t->zoom_level,
                                              counter_text_pos.y + text_size.y * t->zoom_level),
                                       reveal_anchor(settings, goal->text_pos, ANCHOR_TOP_CENTER), io.DisplaySize,
                                       settings, t)) {
                        int counter_text_vtx = draw_list->VtxBuffer.Size;
                        draw_list->AddText(nullptr, main_text_size * t->zoom_level,
                                           counter_text_pos, current_text_color, goal->display_name);
                        if (tracker_vle_fades_element(t, goal->text_pos))
                            tracker_fade_vertices_since(draw_list, counter_text_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                    }

                    // --- VISUAL LAYOUT DRAGGING (TEXT) ---
                    snprintf(drag_id, sizeof(drag_id), "drag_counter_text_%s", goal->root_name);
                    handle_visual_layout_dragging(t, drag_id, counter_text_pos, counter_text_screen_size,
                                                  goal->text_pos, "Counter", goal->display_name, "Text",
                                                  goal->root_name, nullptr, nullptr, &goal->icon_pos);
                    tracker_show_goal_description(t, counter_text_pos,
                                                  ImVec2(counter_text_pos.x + counter_text_screen_size.x,
                                                         counter_text_pos.y + counter_text_screen_size.y),
                                                  'n', goal->root_name);
                }

                // Draw Progress Text
                {
                    float prog_x_center = counter_name_takes_line ? text_x_center : auto_text_x_center;
                    float prog_y = (counter_name_takes_line ? text_y_pos : auto_text_y) +
                                   tracker_name_line_advance(counter_name_takes_line, text_size.y, t->zoom_level);

                    if (settings->use_manual_layout && goal->progress_pos.is_set) {
                        ImVec2 prog_anchor_off = get_anchor_offset(goal->progress_pos.anchor, progress_text_size.x,
                                                                   progress_text_size.y);
                        prog_x_center = ((goal->progress_pos.x + prog_anchor_off.x) * t->zoom_level) + t->camera_offset.
                                        x + (
                                            progress_text_size.x * t->zoom_level) * 0.5f;
                        prog_y = ((goal->progress_pos.y + prog_anchor_off.y) * t->zoom_level) + t->camera_offset.y;
                    }

                    ImVec2 counter_prog_pos = ImVec2(prog_x_center - (progress_text_size.x * t->zoom_level) * 0.5f,
                                                     prog_y);
                    ImVec2 counter_prog_screen_size = ImVec2(progress_text_size.x * t->zoom_level,
                                                             progress_text_size.y * t->zoom_level);
                    bool draw_counter_progress = counter_text_lod && !hide_goal_progress_in_layout &&
                                                 t->zoom_level > LOD_TEXT_SUB_THRESHOLD;

                    if (!draw_counter_progress) {
                        if (capture_counter_layout)
                            record_auto_layout_rect(t, goal->progress_pos, counter_prog_pos, counter_prog_screen_size);
                    } else {
                        if (text_reveal_ok(counter_prog_pos,
                                           ImVec2(counter_prog_pos.x + progress_text_size.x * t->zoom_level,
                                                  counter_prog_pos.y + progress_text_size.y * t->zoom_level),
                                           reveal_anchor(settings, goal->progress_pos, ANCHOR_TOP_CENTER),
                                           io.DisplaySize, settings, t)) {
                            int counter_prog_vtx = draw_list->VtxBuffer.Size;
                            draw_list->AddText(nullptr, sub_font_size * t->zoom_level,
                                               counter_prog_pos, current_text_color, progress_text);
                            if (tracker_vle_fades_element(t, goal->progress_pos))
                                tracker_fade_vertices_since(draw_list, counter_prog_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                        }

                        // --- VISUAL LAYOUT DRAGGING (PROGRESS) ---
                        snprintf(drag_id, sizeof(drag_id), "drag_counter_prog_%s", goal->root_name);
                        handle_visual_layout_dragging(t, drag_id, counter_prog_pos, counter_prog_screen_size,
                                                      goal->progress_pos, "Counter", goal->display_name, "Progress",
                                                      goal->root_name, nullptr, nullptr,
                                                      tracker_progress_hierarchy_parent(
                                                          counter_name_takes_line, goal->icon_pos,
                                                          goal->text_pos));
                    }
                }
            }
        } // End if (is_visible_on_screen)
    }

    current_y += row_max_height;
}

/**
 * @brief Renders the Multi-Stage Goals section.
 * Calculates and displays completion counters based on visibility settings.
 */
static void render_multistage_goals_section(Tracker *t, const AppSettings *settings, float &current_y,
                                            const char *section_title) {
    PROFILE_SCOPE(section_title);
    // LOD Thresholds
    const float LOD_TEXT_SUB_THRESHOLD = settings->lod_text_sub_threshold; // Hide Stage Text
    const float LOD_TEXT_MAIN_THRESHOLD = settings->lod_text_main_threshold; // Hide Main Goal Name

    // Pre-calculate line heights once per frame (Optimization)
    const float main_text_line_height = settings->tracker_font_size;
    const float sub_text_line_height = settings->tracker_sub_font_size;

    int count = t->template_data->multi_stage_goal_count;

    // --- Pre-computation and Filtering for Counters ---
    int total_visible_count = 0; // Count of main multi-stage goals visible based on mode
    int completed_count = 0; // Count of completed main multi-stage goals visible based on mode
    int total_visible_sub_count = 0; // Count of *completable stages* across all relevant goals
    int completed_sub_count = 0; // Count of *completed stages* across all relevant goals

    for (int i = 0; i < count; ++i) {
        MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
        if (!goal || goal->stage_count <= 0) continue; // Skip invalid goals

        // Determine completion status of the main goal
        bool is_goal_considered_complete = (goal->current_stage >= goal->stage_count - 1);

        // Determine visibility of the main goal based on hiding mode
        bool should_hide_based_on_mode = false;
        should_hide_based_on_mode = tracker_should_hide_by_mode(settings, goal->is_hidden, is_goal_considered_complete);

        // Apply Search Filter for counting (check main name AND active stage)
        SubGoal *active_stage_count = goal->stages[goal->current_stage];
        bool name_matches = ms_goal_matches_search(goal, t->search_buffer)
                            || s_linked_top.count(goal->root_name);
        bool stage_matches = stage_matches_search(goal, active_stage_count, t->search_buffer);
        bool goal_matches_search = name_matches || stage_matches;

        // Skip entire goal if hidden by mode OR doesn't match search
        if (should_hide_based_on_mode || !goal_matches_search) continue;

        // --- Count Main Item (Multi-Stage Goal) ---
        total_visible_count++;
        if (is_goal_considered_complete) {
            completed_count++;
        }

        // --- Count Sub-Items (Stages) ---
        // Only count stages if the goal itself isn't template-hidden (already checked above)
        // and has more than one stage (meaning it has completable stages)
        if (goal->stage_count > 1) {
            // Iterate through *completable* stages (all except the last one)
            for (int j = 0; j < goal->stage_count - 1; ++j) {
                // Determine if the *stage* is considered complete
                bool is_stage_complete = ms_stage_cleared(goal, j);

                // Count this stage towards totals as the parent goal is visible
                total_visible_sub_count++;
                if (is_stage_complete) {
                    completed_sub_count++;
                }
            }
        }
    }
    // --- End of Counter Calculation ---


    // --- Section Rendering ---

    // Check if *anything* should be rendered based on search + hiding
    bool section_has_renderable_content = false;
    for (int i = 0; i < count; ++i) {
        MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
        if (!goal || goal->stage_count <= 0) continue;

        bool is_done_render = (goal->current_stage >= goal->stage_count - 1);

        // Apply rendering hiding logic
        bool should_hide_render = false;
        should_hide_render = tracker_should_hide_by_mode(settings, goal->is_hidden, is_done_render);

        // Apply search filter (check main name and current stage text)
        SubGoal *active_stage_render = goal->stages[goal->current_stage];
        bool name_matches_render = ms_goal_matches_search(goal, t->search_buffer)
                                   || s_linked_top.count(goal->root_name);
        bool stage_matches_render = stage_matches_search(goal, active_stage_render, t->search_buffer);

        // Combine hiding and search filter
        if (!should_hide_render && (name_matches_render || stage_matches_render)) {
            section_has_renderable_content = true;
            break; // Found at least one item to render
        }
    }

    if (!section_has_renderable_content) return; // Hide section if no items match filters


    ImGuiIO &io = ImGui::GetIO();

    // Use locked width if layout is locked
    float wrapping_width = t->layout_locked ? t->locked_layout_width : (io.DisplaySize.x / t->zoom_level);


    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    ImU32 text_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                settings->text_color.a);
    ImU32 text_color_faded = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                      ADVANCELY_FADED_ALPHA); // Faded text color
    float scale_factor; // Declare scale_factor here

    // Call separator with calculated counts
    if (!settings->use_manual_layout) {
        // Only if not in manual mode
        render_section_separator(t, settings, current_y, section_title, text_color,
                                 completed_count, total_visible_count,
                                 completed_sub_count, total_visible_sub_count); // Pass stage counts
    }


    // --- Calculate Uniform Item Width (based on items that will be rendered) ---
    // IMPORTANT: Width calculation logic must remain consistent regardless of LOD.
    float uniform_item_width = 0.0f;
    const float horizontal_spacing = 8.0f; // Define the default spacing

    // Check if custom width is enabled for THIS section (Multi-Stage)
    TrackerSection section_id = SECTION_MULTISTAGE;
    if (settings->tracker_section_custom_width_enabled[section_id]) {
        // use fixed width from settings
        uniform_item_width = settings->tracker_section_custom_item_width[section_id];
        if (uniform_item_width < 96.0f) uniform_item_width = 96.0f;
    } else {
        // Dynamic width
        for (int i = 0; i < count; i++) {
            MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
            if (!goal || goal->stage_count <= 0) continue;

            bool is_done_width = (goal->current_stage >= goal->stage_count - 1);

            // Apply rendering hiding logic for width calculation
            bool should_hide_width = false;
            should_hide_width = tracker_should_hide_by_mode(settings, goal->is_hidden, is_done_width);

            // Apply search filter for width calculation
            SubGoal *active_stage_width = goal->stages[goal->current_stage];
            bool name_matches_width = ms_goal_matches_search(goal, t->search_buffer)
                                      || s_linked_top.count(goal->root_name);
            bool stage_matches_width = stage_matches_search(goal, active_stage_width, t->search_buffer);

            // Only consider items that will actually be rendered for width calculation
            if (!should_hide_width && (name_matches_width || stage_matches_width)) {
                // Calculate width needed for text (main name and current stage text)
                float name_width = tracker_cached_name_width(goal->display_name, goal->cached_name_w,
                                                             goal->cached_name_w_font,
                                                             settings->tracker_font_size, t->tracker_font->LegacySize);

                // Format stage text including progress if applicable
                char stage_text_width_calc[256];
                char stage_suffix_width_calc[48];
                ms_stage_progress_suffix(stage_suffix_width_calc, sizeof(stage_suffix_width_calc),
                                         active_stage_width);
                snprintf(stage_text_width_calc, sizeof(stage_text_width_calc), "%s%s",
                         ms_stage_shown_text(goal, goal->current_stage), stage_suffix_width_calc);
                // Scale for stage text width calculation
                float stage_width = tracker_cached_text_width(stage_text_width_calc, goal->cached_prog_text,
                                                              (int) sizeof(goal->cached_prog_text), goal->cached_prog_w,
                                                              goal->cached_prog_font,
                                                              settings->tracker_sub_font_size,
                                                              t->tracker_font->LegacySize);

                // Required width is the max needed for either line
                float required_text_width = fmaxf(name_width, stage_width);
                // Ensure minimum width accommodates the 96px background
                uniform_item_width = fmaxf(uniform_item_width, fmaxf(96.0f, required_text_width));
            }
        }
        // Add default spacing ONLY in dynamic mode
        uniform_item_width += horizontal_spacing;
    }
    // --- End of Width Calculation ---

    // --- GLOBAL HYBRID SHIFT ---
    float padding = 50.0f;
    float wrap_limit = wrapping_width - padding;
    if (settings->use_manual_layout) {
        padding = get_global_safe_x(t);

        // Auto-layout items start to the right of the manual block, so the wrap limit has to be
        // measured from that start. Otherwise they collapse into a single column.
        wrap_limit = padding + fmaxf(wrapping_width - 100.0f, uniform_item_width);
    }
    float current_x = padding, row_max_height = 0.0f;

    // Adjust vertical spacing
    const float vertical_spacing = settings->tracker_vertical_spacing; // Changed from 16.0f


    // --- Rendering Loop ---
    for (int i = 0; i < count; i++) {
        MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
        if (!goal || goal->stage_count <= 0) continue;

        bool is_done_render = (goal->current_stage >= goal->stage_count - 1);

        // Apply rendering hiding logic
        bool should_hide_render = false;
        should_hide_render = tracker_should_hide_by_mode(settings, goal->is_hidden, is_done_render);

        // Apply search filter
        SubGoal *active_stage_render = goal->stages[goal->current_stage];
        bool name_matches_render = ms_goal_matches_search(goal, t->search_buffer)
                                   || s_linked_top.count(goal->root_name);
        bool stage_matches_render = stage_matches_search(goal, active_stage_render, t->search_buffer);

        // Skip rendering if hidden or doesn't match search
        if (should_hide_render || (!name_matches_render && !stage_matches_render)) {
            continue;
        }


        // --- Item Height and Layout (OPTIMIZED) ---
        // Calculate height using Math: Icon bg (96) + main name height + padding (4) + stage text height + padding (4)
        // Multi-Stage goals always have both lines of text
        bool goal_name_empty = goal->display_name[0] == '\0';
        float item_height = 96.0f + (goal_name_empty ? 0.0f : main_text_line_height) + 4.0f +
                            sub_text_line_height + 4.0f;

        // Skip auto-layout items that are fully hidden in manual layout
        bool goal_layout_hiding_active = tracker_layout_hiding_active(settings, is_done_render);
        if (settings->use_manual_layout && !goal->icon_pos.is_set &&
            goal->icon_pos.is_hidden_in_layout && goal->text_pos.is_hidden_in_layout &&
            goal->progress_pos.is_hidden_in_layout && goal_layout_hiding_active) {
            continue;
        }

        float item_x = current_x;
        float item_y = current_y;

        if (settings->use_manual_layout && goal->icon_pos.is_set) {
            ImVec2 anchor_off = get_anchor_offset(goal->icon_pos.anchor, 96.0f, 96.0f);
            item_x = goal->icon_pos.x + anchor_off.x;
            item_y = goal->icon_pos.y + anchor_off.y;
        } else {
            // Procedural Auto-Layout Wrapping
            if (current_x > padding && (current_x + uniform_item_width) > wrap_limit) {
                current_x = padding;
                current_y += row_max_height;
                row_max_height = 0.0f;
                item_x = current_x;
                item_y = current_y;
            }
        }

        ImVec2 screen_pos = ImVec2((item_x * t->zoom_level) + t->camera_offset.x,
                                   (item_y * t->zoom_level) + t->camera_offset.y);

        // --- Culling Logic ---
        ImVec2 item_size_on_screen = ImVec2(uniform_item_width * t->zoom_level, item_height * t->zoom_level);
        bool is_visible_on_screen = !(screen_pos.x > io.DisplaySize.x || (screen_pos.x + item_size_on_screen.x) < 0 ||
                                      screen_pos.y > io.DisplaySize.y || (screen_pos.y + item_size_on_screen.y) < 0);

        // Disable coarse parent culling in manual layout so detached text/criteria don't vanish
        if (settings->use_manual_layout) {
            is_visible_on_screen = true;
        }

        // Per-position hiding for manual layout (multi-stage goals)
        bool hide_goal_icon_in_layout = settings->use_manual_layout && goal->icon_pos.is_hidden_in_layout &&
                                        goal_layout_hiding_active;
        bool hide_goal_text_in_layout = settings->use_manual_layout && goal->text_pos.is_hidden_in_layout &&
                                        goal_layout_hiding_active;
        bool hide_goal_progress_in_layout = settings->use_manual_layout && goal->progress_pos.is_hidden_in_layout &&
                                            goal_layout_hiding_active;

        // --- Rendering Core Logic ---
        if (is_visible_on_screen) {
            // --- String Formatting and Text Sizing (Only if visible) ---
            char stage_text[256];
            char stage_suffix[48];
            ms_stage_progress_suffix(stage_suffix, sizeof(stage_suffix), active_stage_render);
            snprintf(stage_text, sizeof(stage_text), "%s%s", ms_stage_shown_text(goal, goal->current_stage),
                     stage_suffix);

            // Only measure if drawn. text_size is also needed whenever the stage text shows,
            // since the stage is positioned below the (reserved) main-name height.
            bool show_goal_text = (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD) && !hide_goal_text_in_layout;
            bool show_goal_stage = (t->zoom_level > LOD_TEXT_SUB_THRESHOLD) && !hide_goal_progress_in_layout;
            ImVec2 text_size = ImVec2(0, 0);
            if ((show_goal_text || show_goal_stage) && !goal_name_empty) {
                SET_FONT_SCALE(settings->tracker_font_size, t->tracker_font->LegacySize);
                text_size = ImGui::CalcTextSize(goal->display_name); // Uses main tracker_font_size
                RESET_FONT_SCALE();
            }

            ImVec2 stage_text_size = ImVec2(0, 0);
            if (show_goal_stage) {
                SET_FONT_SCALE(settings->tracker_sub_font_size, t->tracker_font->LegacySize);
                stage_text_size = ImGui::CalcTextSize(stage_text);
                RESET_FONT_SCALE();
            }

            ImVec2 bg_size = ImVec2(96.0f, 96.0f);

            // Select texture *pair* and render
            SDL_Texture *static_bg = t->adv_bg;
            AnimatedTexture *anim_bg = t->adv_bg_anim;

            if (goal->current_stage >= goal->stage_count - 1) {
                static_bg = t->adv_bg_done;
                anim_bg = t->adv_bg_done_anim;
            } else if (ms_cleared_stage_count(goal) > 0) {
                static_bg = t->adv_bg_half_done;
                anim_bg = t->adv_bg_half_done_anim;
            }

            SDL_Texture *texture_to_draw = static_bg;
            if (anim_bg && anim_bg->frame_count > 0) {
                // --- Standard GIF Frame Selection Logic ---
                if (anim_bg->delays && anim_bg->total_duration > 0) {
                    Uint32 current_ticks = SDL_GetTicks();
                    Uint32 elapsed_time = current_ticks % anim_bg->total_duration;
                    int current_frame = 0;
                    Uint32 time_sum = 0;
                    for (int frame_idx = 0; frame_idx < anim_bg->frame_count; ++frame_idx) {
                        time_sum += anim_bg->delays[frame_idx];
                        if (elapsed_time < time_sum) {
                            current_frame = frame_idx;
                            break;
                        }
                    }
                    texture_to_draw = anim_bg->frames[current_frame];
                } else {
                    texture_to_draw = anim_bg->frames[0];
                }
            }

            // Render Background
            int ms_icon_vtx = draw_list->VtxBuffer.Size;
            ImVec2 bg_max = ImVec2(screen_pos.x + bg_size.x * t->zoom_level,
                                   screen_pos.y + bg_size.y * t->zoom_level);
            if (!hide_goal_icon_in_layout && texture_to_draw && rect_on_screen(screen_pos, bg_max, io.DisplaySize))
                draw_list->AddImage((void *) texture_to_draw, screen_pos, bg_max);

            // Render Icon (Animated or Static)
            // --- Start GIF Frame Selection Logic ---

            // Determine which texture source to use
            AnimatedTexture *anim_src = goal->anim_texture;
            SDL_Texture *static_src = goal->texture;

            if (goal->use_stage_icons && goal->stage_count > 0) {
                // Use the icon of the current stage
                int stage_idx = goal->current_stage;
                // Safety clamp (though current_stage should rarely exceed bounds)
                if (stage_idx >= goal->stage_count) stage_idx = goal->stage_count - 1;

                // If flag is set, stage icon takes precedence
                if (goal->stages[stage_idx]->anim_texture || goal->stages[stage_idx]->texture) {
                    anim_src = goal->stages[stage_idx]->anim_texture;
                    static_src = goal->stages[stage_idx]->texture;
                }
            }

            if (anim_src && anim_src->frame_count > 0) {
                if (anim_src->delays && anim_src->total_duration > 0) {
                    Uint32 current_ticks = SDL_GetTicks();
                    Uint32 elapsed_time = current_ticks % anim_src->total_duration;
                    int current_frame = 0;
                    Uint32 time_sum = 0;
                    for (int frame_idx = 0; frame_idx < anim_src->frame_count; ++frame_idx) {
                        time_sum += anim_src->delays[frame_idx];
                        if (elapsed_time < time_sum) {
                            current_frame = frame_idx;
                            break;
                        }
                    }
                    texture_to_draw = anim_src->frames[current_frame];
                } else {
                    // Fallback if no timing info
                    texture_to_draw = anim_src->frames[0];
                }
            } else if (static_src) {
                // Static texture
                texture_to_draw = static_src;
            }
            // --- End GIF Frame Selection Logic ---

            if (texture_to_draw) {
                // --- Start Icon Scaling and Centering Logic (64x64 box) ---
                float tex_w = 0.0f, tex_h = 0.0f;
                SDL_GetTextureSize(texture_to_draw, &tex_w, &tex_h);
                ImVec2 target_box_size = ImVec2(settings->adv_icon_size * t->zoom_level,
                                                settings->adv_icon_size * t->zoom_level);
                // Target box size on screen
                float scale_factor = 1.0f;
                if (tex_w > 0 && tex_h > 0) {
                    // Avoid division by zero
                    scale_factor = fminf(target_box_size.x / tex_w, target_box_size.y / tex_h);
                }
                ImVec2 scaled_size = ImVec2(tex_w * scale_factor, tex_h * scale_factor); // Scaled size on screen
                ImVec2 box_p_min = ImVec2(screen_pos.x + settings->adv_icon_offset_x * t->zoom_level,
                                          screen_pos.y + settings->adv_icon_offset_y * t->zoom_level);
                // 16.0f to CENTER the icons
                // Top-left of 64x64 box on screen
                ImVec2 icon_padding = ImVec2((target_box_size.x - scaled_size.x) * 0.5f,
                                             (target_box_size.y - scaled_size.y) * 0.5f); // Padding within the box
                ImVec2 p_min = ImVec2(box_p_min.x + icon_padding.x, box_p_min.y + icon_padding.y);
                // Final top-left for drawing
                ImVec2 p_max = ImVec2(p_min.x + scaled_size.x, p_min.y + scaled_size.y);
                // Final bottom-right for drawing
                if (!hide_goal_icon_in_layout && rect_on_screen(p_min, p_max, io.DisplaySize))
                    draw_list->AddImage((void *) texture_to_draw, p_min, p_max);
                // --- End Icon Scaling and Centering Logic ---
            }
            if (tracker_vle_fades_element(t, goal->icon_pos))
                tracker_fade_vertices_since(draw_list, ms_icon_vtx, VLE_HIDDEN_ELEMENT_ALPHA);

            // --- VISUAL LAYOUT DRAGGING (ICON) ---
            char drag_id[256];
            snprintf(drag_id, sizeof(drag_id), "drag_ms_icon_%s", goal->root_name);
            handle_visual_layout_dragging(t, drag_id, screen_pos,
                                          ImVec2(bg_size.x * t->zoom_level, bg_size.y * t->zoom_level),
                                          goal->icon_pos, "Multi-Stage Goal", goal->display_name, "Icon",
                                          goal->root_name);
            // Nothing is drawn here when the manual layout hides the icon, so nothing to explain.
            if (!hide_goal_icon_in_layout) {
                tracker_show_multi_stage_description(t, screen_pos, bg_max, goal);
            }

            // Render Text (Main Name and Current Stage Text)
            float main_font_size = settings->tracker_font_size;
            float sub_font_size = settings->tracker_sub_font_size;
            ImU32 current_text_color = tracker_is_faded_by_mode(settings, is_done_render)
                                           ? text_color_faded
                                           : text_color; // Fade if done

            // --- TEXT CENTERING AND POSITIONING ---
            float text_x_center = screen_pos.x + (bg_size.x * t->zoom_level) * 0.5f;
            float text_y_pos = screen_pos.y + bg_size.y * t->zoom_level + (4.0f * t->zoom_level);
            float auto_text_x_center = text_x_center;
            float auto_text_y = text_y_pos;

            if (settings->use_manual_layout && goal->text_pos.is_set) {
                ImVec2 text_anchor_off = get_anchor_offset(goal->text_pos.anchor, text_size.x, text_size.y);
                text_x_center = ((goal->text_pos.x + text_anchor_off.x) * t->zoom_level) + t->camera_offset.x + (
                                    text_size.x * t->zoom_level)
                                * 0.5f;
                text_y_pos = ((goal->text_pos.y + text_anchor_off.y) * t->zoom_level) + t->camera_offset.y;
            }

            // Draw Main Name (centered)
            // LOD: Hide main name if zoomed out too far
            ImVec2 ms_text_pos = ImVec2(text_x_center - (text_size.x * t->zoom_level) * 0.5f, text_y_pos);
            ImVec2 ms_text_screen_size = ImVec2(text_size.x * t->zoom_level, text_size.y * t->zoom_level);
            bool ms_name_takes_line = tracker_name_takes_line(goal->display_name, hide_goal_text_in_layout);
            if ((t->zoom_level <= LOD_TEXT_MAIN_THRESHOLD || !ms_name_takes_line) && tracker_layout_capture_active(t))
                record_auto_layout_rect(t, goal->text_pos, ms_text_pos, ms_text_screen_size);
            if (t->zoom_level > LOD_TEXT_MAIN_THRESHOLD && ms_name_takes_line) {
                if (!hide_goal_text_in_layout &&
                    text_reveal_ok(ms_text_pos,
                                   ImVec2(ms_text_pos.x + text_size.x * t->zoom_level,
                                          ms_text_pos.y + text_size.y * t->zoom_level),
                                   reveal_anchor(settings, goal->text_pos, ANCHOR_TOP_CENTER), io.DisplaySize, settings,
                                   t)) {
                    int ms_text_vtx = draw_list->VtxBuffer.Size;
                    draw_list->AddText(nullptr, main_font_size * t->zoom_level,
                                       ms_text_pos, current_text_color, goal->display_name);
                    if (tracker_vle_fades_element(t, goal->text_pos))
                        tracker_fade_vertices_since(draw_list, ms_text_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                }

                // --- VISUAL LAYOUT DRAGGING (TEXT) ---
                snprintf(drag_id, sizeof(drag_id), "drag_ms_text_%s", goal->root_name);
                handle_visual_layout_dragging(t, drag_id, ms_text_pos, ms_text_screen_size,
                                              goal->text_pos, "Multi-Stage Goal", goal->display_name, "Text",
                                              goal->root_name, nullptr, nullptr, &goal->icon_pos);
                if (!hide_goal_text_in_layout) {
                    tracker_show_multi_stage_description(t, ms_text_pos,
                                                         ImVec2(ms_text_pos.x + ms_text_screen_size.x,
                                                                ms_text_pos.y + ms_text_screen_size.y),
                                                         goal);
                }
            }

            // Draw Current Stage Text (uses sub_font_size)
            float stage_text_y = (ms_name_takes_line ? text_y_pos : auto_text_y) +
                                 tracker_name_line_advance(ms_name_takes_line, text_size.y, t->zoom_level);
            float stage_text_x_center = ms_name_takes_line ? text_x_center : auto_text_x_center;

            // Apply manual progress_pos if set
            if (settings->use_manual_layout && goal->progress_pos.is_set) {
                ImVec2 prog_anchor_off = get_anchor_offset(goal->progress_pos.anchor, stage_text_size.x,
                                                           stage_text_size.y);
                stage_text_x_center = ((goal->progress_pos.x + prog_anchor_off.x) * t->zoom_level) + t->camera_offset.x
                                      + (
                                          stage_text_size.x * t->zoom_level) * 0.5f;
                stage_text_y = ((goal->progress_pos.y + prog_anchor_off.y) * t->zoom_level) + t->camera_offset.y;
            }

            // LOD: Hide stage text if zoomed out
            ImVec2 ms_stage_pos = ImVec2(stage_text_x_center - (stage_text_size.x * t->zoom_level) * 0.5f,
                                         stage_text_y);
            ImVec2 ms_stage_screen_size = ImVec2(stage_text_size.x * t->zoom_level,
                                                 stage_text_size.y * t->zoom_level);
            if (t->zoom_level <= LOD_TEXT_SUB_THRESHOLD && tracker_layout_capture_active(t))
                record_auto_layout_rect(t, goal->progress_pos, ms_stage_pos, ms_stage_screen_size);
            if (t->zoom_level > LOD_TEXT_SUB_THRESHOLD) {
                if (!hide_goal_progress_in_layout &&
                    text_reveal_ok(ms_stage_pos,
                                   ImVec2(ms_stage_pos.x + stage_text_size.x * t->zoom_level,
                                          ms_stage_pos.y + stage_text_size.y * t->zoom_level),
                                   reveal_anchor(settings, goal->progress_pos, ANCHOR_TOP_CENTER), io.DisplaySize,
                                   settings, t)) {
                    int ms_stage_vtx = draw_list->VtxBuffer.Size;
                    draw_list->AddText(nullptr, sub_font_size * t->zoom_level,
                                       ms_stage_pos, current_text_color, stage_text); // Use formatted stage text
                    if (tracker_vle_fades_element(t, goal->progress_pos))
                        tracker_fade_vertices_since(draw_list, ms_stage_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                }

                // --- VISUAL LAYOUT DRAGGING (PROGRESS) ---
                snprintf(drag_id, sizeof(drag_id), "drag_ms_prog_%s", goal->root_name);
                handle_visual_layout_dragging(t, drag_id, ms_stage_pos, ms_stage_screen_size,
                                              goal->progress_pos, "Multi-Stage Goal", goal->display_name, "Progress",
                                              goal->root_name, nullptr, nullptr,
                                              tracker_progress_hierarchy_parent(
                                                  ms_name_takes_line, goal->icon_pos, goal->text_pos));
                if (!hide_goal_progress_in_layout) {
                    tracker_show_multi_stage_description(t, ms_stage_pos,
                                                         ImVec2(ms_stage_pos.x + ms_stage_screen_size.x,
                                                                ms_stage_pos.y + ms_stage_screen_size.y),
                                                         goal);
                }
            }
        } // End if (is_visible_on_screen)

        // --- Update Layout Position ---
        current_x += uniform_item_width; // Use the final uniform_item_width directly
        row_max_height = fmaxf(row_max_height, item_height + vertical_spacing);
    }
    // --- End Rendering Loop ---

    // Update vertical position for the next section
    current_y += row_max_height;
}



/**
 * @brief Renders decoration elements (text headers, lines, arrows) on the tracker map.
 * Only renders when manual layout mode is active.
 */
static void render_decorations(Tracker *t, const AppSettings *settings) {
    PROFILE_SCOPE("render_decorations");
    if (!settings->use_manual_layout) return;
    if (!t->template_data || t->template_data->decoration_count <= 0) return;

    ImDrawList *draw_list = ImGui::GetWindowDrawList();
    ImU32 text_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                settings->text_color.a);
    float main_font_size = settings->tracker_font_size;

    for (int i = 0; i < t->template_data->decoration_count; i++) {
        DecorationElement *elem = t->template_data->decorations[i];
        if (!elem) continue;

        switch (elem->type) {
            case DECORATION_TEXT_HEADER: {
                if (elem->display_text[0] == '\0') continue;

                // Check if hidden in manual layout
                if (elem->pos.is_hidden_in_layout && settings->goal_hiding_mode != SHOW_ALL) continue;

                // Measure text
                float scale_factor;
                SET_FONT_SCALE(main_font_size, t->tracker_font->LegacySize);
                ImVec2 text_size = ImGui::CalcTextSize(elem->display_text);
                RESET_FONT_SCALE();

                // Position
                float text_x, text_y;
                if (elem->pos.is_set) {
                    ImVec2 anchor_off = get_anchor_offset(elem->pos.anchor, text_size.x, text_size.y);
                    text_x = ((elem->pos.x + anchor_off.x) * t->zoom_level) + t->camera_offset.x;
                    text_y = ((elem->pos.y + anchor_off.y) * t->zoom_level) + t->camera_offset.y;
                } else {
                    // Fallback: render at a default position (shouldn't normally happen)
                    text_x = (100.0f * t->zoom_level) + t->camera_offset.x;
                    text_y = (100.0f * t->zoom_level) + t->camera_offset.y;
                }

                // LOD: Use main text threshold
                if (t->zoom_level > settings->lod_text_main_threshold) {
                    ImVec2 header_min(text_x, text_y);
                    ImVec2 header_max(text_x + text_size.x * t->zoom_level, text_y + text_size.y * t->zoom_level);
                    if (text_reveal_ok(header_min, header_max,
                                       elem->pos.is_set ? elem->pos.anchor : ANCHOR_TOP_LEFT,
                                       ImGui::GetIO().DisplaySize, settings, t)) {
                        int header_vtx = draw_list->VtxBuffer.Size;
                        draw_list->AddText(nullptr, main_font_size * t->zoom_level,
                                           ImVec2(text_x, text_y),
                                           text_color, elem->display_text);
                        if (t->is_visual_layout_editing && elem->pos.is_hidden_in_layout)
                            tracker_fade_vertices_since(draw_list, header_vtx, VLE_HIDDEN_ELEMENT_ALPHA);
                        tracker_show_goal_description(t, header_min, header_max, 'd', elem->id);
                    }

                    // Visual layout dragging
                    char drag_id[128];
                    snprintf(drag_id, sizeof(drag_id), "drag_deco_%s", elem->id);
                    handle_visual_layout_dragging(t, drag_id,
                                                  ImVec2(text_x, text_y),
                                                  ImVec2(text_size.x * t->zoom_level, text_size.y * t->zoom_level),
                                                  elem->pos, "Decoration", elem->display_text, "Text",
                                                  elem->id);
                }
                break;
            }

            case DECORATION_LINE: {
                // Compute screen positions for both endpoints
                float x1, y1, x2, y2;
                if (elem->pos.is_set) {
                    x1 = (elem->pos.x * t->zoom_level) + t->camera_offset.x;
                    y1 = (elem->pos.y * t->zoom_level) + t->camera_offset.y;
                } else {
                    x1 = (100.0f * t->zoom_level) + t->camera_offset.x;
                    y1 = (100.0f * t->zoom_level) + t->camera_offset.y;
                }
                if (elem->pos2.is_set) {
                    x2 = (elem->pos2.x * t->zoom_level) + t->camera_offset.x;
                    y2 = (elem->pos2.y * t->zoom_level) + t->camera_offset.y;
                } else {
                    x2 = (200.0f * t->zoom_level) + t->camera_offset.x;
                    y2 = (100.0f * t->zoom_level) + t->camera_offset.y;
                }

                // Apply opacity to the tracker font color
                ImU32 line_color = IM_COL32(settings->text_color.r, settings->text_color.g,
                                            settings->text_color.b,
                                            (int) (settings->text_color.a * elem->opacity));

                float scaled_thickness = elem->thickness * t->zoom_level;
                draw_list->AddLine(ImVec2(x1, y1), ImVec2(x2, y2), line_color, scaled_thickness);

                // Visual layout dragging for the whole line (drag from the midpoint)
                if (t->is_visual_layout_editing) {
                    // Endpoint 1 drag handle
                    float handle_size = fmaxf(8.0f, scaled_thickness * 2.0f);
                    char drag_id_p1[128];
                    snprintf(drag_id_p1, sizeof(drag_id_p1), "drag_deco_%s_p1", elem->id);
                    handle_visual_layout_dragging(t, drag_id_p1,
                                                  ImVec2(x1 - handle_size * 0.5f, y1 - handle_size * 0.5f),
                                                  ImVec2(handle_size, handle_size),
                                                  elem->pos, "Decoration", elem->id, "Endpoint 1",
                                                  elem->id);

                    // Endpoint 2 drag handle
                    char drag_id_p2[128];
                    snprintf(drag_id_p2, sizeof(drag_id_p2), "drag_deco_%s_p2", elem->id);
                    handle_visual_layout_dragging(t, drag_id_p2,
                                                  ImVec2(x2 - handle_size * 0.5f, y2 - handle_size * 0.5f),
                                                  ImVec2(handle_size, handle_size),
                                                  elem->pos2, "Decoration", elem->id, "Endpoint 2",
                                                  elem->id);

                    // Whole-line drag handle at center of the line
                    float mid_x = (x1 + x2) * 0.5f;
                    float mid_y = (y1 + y2) * 0.5f;
                    float line_handle_size = fmaxf(handle_size, scaled_thickness * 3.0f);

                    // Draw a midpoint marker so users know where to grab
                    float marker_radius = fmaxf(4.0f, scaled_thickness * 0.8f);
                    draw_list->AddCircleFilled(ImVec2(mid_x, mid_y), marker_radius,
                                               IM_COL32(255, 255, 255, 180));
                    draw_list->AddCircle(ImVec2(mid_x, mid_y), marker_radius,
                                         IM_COL32(0, 0, 0, 200), 0, 1.5f);

                    char drag_id_line[128];
                    snprintf(drag_id_line, sizeof(drag_id_line), "drag_deco_%s_line", elem->id);

                    // Custom dual-endpoint dragging from the line's center
                    ImGui::PushID(drag_id_line);
                    ImVec2 line_handle_pos = ImVec2(mid_x - line_handle_size * 0.5f,
                                                    mid_y - line_handle_size * 0.5f);
                    ImGui::SetCursorScreenPos(line_handle_pos);
                    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                    ImGui::InvisibleButton("##drag_handle", ImVec2(line_handle_size, line_handle_size));
                    ImGui::PopItemFlag();

                    bool is_line_dragging = ImGui::IsItemActive() &&
                                            ImGui::IsMouseDragging(ImGuiMouseButton_Left);
                    bool is_line_hovered = ImGui::IsItemHovered();
                    bool is_line_just_clicked = ImGui::IsItemActivated();

                    // Register both endpoints for selection hit-testing
                    s_visual_layout_items.push_back({
                        line_handle_pos,
                        ImVec2(line_handle_size, line_handle_size),
                        &elem->pos
                    });
                    s_visual_layout_items.push_back({
                        line_handle_pos,
                        ImVec2(line_handle_size, line_handle_size),
                        &elem->pos2
                    });

                    if (is_line_hovered || ImGui::IsItemActive()) {
                        t->visual_item_interacted_this_frame = true;
                    }

                    // Handle click-to-select for whole-line drag
                    if (is_line_just_clicked) {
                        ImGuiIO &click_io = ImGui::GetIO();
                        bool ctrl_held = click_io.KeyCtrl;
                        bool either_selected = s_visual_selected_items.count(&elem->pos) > 0 ||
                                               s_visual_selected_items.count(&elem->pos2) > 0;
                        t->visual_deselect_candidate = nullptr;
                        if (ctrl_held) {
                            // Ctrl+Click: toggle both endpoints in the selection
                            if (either_selected) {
                                s_visual_selected_items.erase(&elem->pos);
                                s_visual_selected_items.erase(&elem->pos2);
                            } else {
                                s_visual_selected_items.insert(&elem->pos);
                                s_visual_selected_items.insert(&elem->pos2);
                            }
                        } else if (!either_selected) {
                            s_visual_selected_items.clear();
                            s_visual_selected_items.insert(&elem->pos);
                            s_visual_selected_items.insert(&elem->pos2);
                        } else {
                            // Already selected (without Ctrl): a plain click on release deselects it.
                            t->visual_deselect_candidate = &elem->pos;
                        }

                        // Signal the editor to select this decoration
                        strncpy(t->visual_drag_root_name, elem->id, sizeof(t->visual_drag_root_name) - 1);
                        t->visual_drag_root_name[sizeof(t->visual_drag_root_name) - 1] = '\0';
                        strncpy(t->visual_drag_goal_type, "Decoration", sizeof(t->visual_drag_goal_type) - 1);
                        t->visual_drag_goal_type[sizeof(t->visual_drag_goal_type) - 1] = '\0';
                        t->visual_drag_child_root_name[0] = '\0';
                        t->visual_layout_just_clicked = true;
                    }

                    // Plain click (no drag) on an already-selected line deselects both endpoints.
                    if (ImGui::IsItemDeactivated()) {
                        if (t->visual_deselect_candidate == &elem->pos &&
                            !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left)) {
                            s_visual_selected_items.erase(&elem->pos);
                            s_visual_selected_items.erase(&elem->pos2);
                        }
                        t->visual_deselect_candidate = nullptr;
                    }

                    if (is_line_dragging) {
                        ImGuiIO &io = ImGui::GetIO();

                        strncpy(t->visual_drag_root_name, elem->id,
                                sizeof(t->visual_drag_root_name) - 1);
                        t->visual_drag_root_name[sizeof(t->visual_drag_root_name) - 1] = '\0';
                        strncpy(t->visual_drag_goal_type, "Decoration",
                                sizeof(t->visual_drag_goal_type) - 1);
                        t->visual_drag_goal_type[sizeof(t->visual_drag_goal_type) - 1] = '\0';
                        t->visual_drag_child_root_name[0] = '\0';

                        if (!elem->pos.is_set) {
                            elem->pos.is_set = true;
                            elem->pos.x = roundf((x1 - t->camera_offset.x) / t->zoom_level);
                            elem->pos.y = roundf((y1 - t->camera_offset.y) / t->zoom_level);
                        }
                        if (!elem->pos2.is_set) {
                            elem->pos2.is_set = true;
                            elem->pos2.x = roundf((x2 - t->camera_offset.x) / t->zoom_level);
                            elem->pos2.y = roundf((y2 - t->camera_offset.y) / t->zoom_level);
                        }

                        float dx = io.MouseDelta.x / t->zoom_level;
                        float dy = io.MouseDelta.y / t->zoom_level;

                        // Move both line endpoints
                        elem->pos.x = fminf(fmaxf(roundf(elem->pos.x + dx), -MANUAL_POS_MAX),
                                            MANUAL_POS_MAX);
                        elem->pos.y = fminf(fmaxf(roundf(elem->pos.y + dy), -MANUAL_POS_MAX),
                                            MANUAL_POS_MAX);
                        elem->pos2.x = fminf(fmaxf(roundf(elem->pos2.x + dx), -MANUAL_POS_MAX),
                                             MANUAL_POS_MAX);
                        elem->pos2.y = fminf(fmaxf(roundf(elem->pos2.y + dy), -MANUAL_POS_MAX),
                                             MANUAL_POS_MAX);

                        // Multi-drag: move all other selected items
                        bool line_is_selected = s_visual_selected_items.count(&elem->pos) > 0 ||
                                                s_visual_selected_items.count(&elem->pos2) > 0;
                        if (line_is_selected) {
                            for (ManualPos *sel_pos: s_visual_selected_items) {
                                if (sel_pos == &elem->pos || sel_pos == &elem->pos2) continue;
                                // Keep still-automatic children automatic when an ancestor is selected.
                                if (!sel_pos->is_set && visual_pos_has_selected_ancestor(sel_pos)) continue;
                                init_unset_pos_from_screen(sel_pos, t->zoom_level, t->camera_offset);
                                sel_pos->x = fminf(fmaxf(roundf(sel_pos->x + dx), -MANUAL_POS_MAX),
                                                   MANUAL_POS_MAX);
                                sel_pos->y = fminf(fmaxf(roundf(sel_pos->y + dy), -MANUAL_POS_MAX),
                                                   MANUAL_POS_MAX);
                            }
                        }

                        t->visual_layout_just_dragged = true;
                        SDL_SetAtomicInt(&g_templates_changed, 1);
                    }

                    // Tooltip showing both endpoints
                    if (is_line_hovered || is_line_dragging) {
                        if (is_line_hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
                        char tooltip[512];
                        if (is_line_dragging) {
                            snprintf(tooltip, sizeof(tooltip),
                                     "Decoration: \"%s\" - Line\n\n"
                                     "Endpoint 1:  X: %.0f   Y: %.0f\n"
                                     "Endpoint 2:  X: %.0f   Y: %.0f",
                                     elem->id,
                                     elem->pos.x, elem->pos.y,
                                     elem->pos2.x, elem->pos2.y);
                        } else {
                            snprintf(tooltip, sizeof(tooltip),
                                     "Decoration: \"%s\" - Line\n\n"
                                     "Endpoint 1:  X: %.0f   Y: %.0f\n"
                                     "Endpoint 2:  X: %.0f   Y: %.0f\n"
                                     "Drag to reposition entire line.\n"
                                     "Arrow keys nudge the selection by 1 pixel.",
                                     elem->id,
                                     elem->pos.x, elem->pos.y,
                                     elem->pos2.x, elem->pos2.y);
                        }
                        ImGui::SetTooltip("%s", tooltip);
                    }
                    ImGui::PopID();
                }
                break;
            }
            case DECORATION_ARROW: {
                // --- Determine arrow opacity based on linked goal completion ---
                bool start_completed = is_goal_completed_by_root(t->template_data, elem->start_goal_root,
                                                                 elem->start_goal_stage, nullptr);
                bool end_completed = is_goal_completed_by_root(t->template_data, elem->end_goal_root,
                                                               elem->end_goal_stage, nullptr);

                // Hide arrow if its end goal is hidden by HIDE_ALL_COMPLETED (or its inverse, which hides
                // goals that are not yet completed) or by SHOW_ONLY_INCOMPLETE.
                if (elem->end_goal_root[0] != '\0' &&
                    (settings->goal_hiding_mode == HIDE_ALL_COMPLETED ||
                     settings->goal_hiding_mode == SHOW_ONLY_INCOMPLETE) &&
                    (settings->invert_hiding_mode ? !end_completed : end_completed)) {
                    break;
                }

                // Determine effective opacity
                float effective_opacity;
                if (elem->start_goal_root[0] == '\0') {
                    // No start goal linked - use opacity_after (fully visible)
                    effective_opacity = elem->opacity_after;
                } else {
                    effective_opacity = start_completed ? elem->opacity_after : elem->opacity_before;
                }

                ImU32 arrow_color = IM_COL32(settings->text_color.r, settings->text_color.g,
                                             settings->text_color.b,
                                             (int) (settings->text_color.a * effective_opacity));

                float scaled_thickness = elem->thickness * t->zoom_level;

                // Build the full path: tail -> bends -> tip
                // Max points = 2 (tail + tip) + MAX_ARROW_BENDS
                float pts_x[MAX_ARROW_BENDS + 2];
                float pts_y[MAX_ARROW_BENDS + 2];
                int pt_count = 0;

                // Tail (pos)
                if (elem->pos.is_set) {
                    pts_x[pt_count] = (elem->pos.x * t->zoom_level) + t->camera_offset.x;
                    pts_y[pt_count] = (elem->pos.y * t->zoom_level) + t->camera_offset.y;
                } else {
                    pts_x[pt_count] = (100.0f * t->zoom_level) + t->camera_offset.x;
                    pts_y[pt_count] = (100.0f * t->zoom_level) + t->camera_offset.y;
                }
                pt_count++;

                // Bends
                for (int b = 0; b < elem->bend_count; b++) {
                    if (elem->bends[b].is_set) {
                        pts_x[pt_count] = (elem->bends[b].x * t->zoom_level) + t->camera_offset.x;
                        pts_y[pt_count] = (elem->bends[b].y * t->zoom_level) + t->camera_offset.y;
                    } else {
                        pts_x[pt_count] = (150.0f * t->zoom_level) + t->camera_offset.x;
                        pts_y[pt_count] = (100.0f * t->zoom_level) + t->camera_offset.y;
                    }
                    pt_count++;
                }

                // Tip (pos2)
                if (elem->pos2.is_set) {
                    pts_x[pt_count] = (elem->pos2.x * t->zoom_level) + t->camera_offset.x;
                    pts_y[pt_count] = (elem->pos2.y * t->zoom_level) + t->camera_offset.y;
                } else {
                    pts_x[pt_count] = (200.0f * t->zoom_level) + t->camera_offset.x;
                    pts_y[pt_count] = (100.0f * t->zoom_level) + t->camera_offset.y;
                }
                pt_count++;

                // Compute arrowhead geometry: the line ends at the arrowhead base,
                // and the triangle extends beyond to the tip (drag point).
                float scaled_head = elem->arrowhead_size * t->zoom_level;
                float ndx_tip = 0.0f, ndy_tip = 0.0f; // Normalized direction of last segment
                bool has_arrowhead = false;

                if (pt_count >= 2) {
                    float tip_x = pts_x[pt_count - 1];
                    float tip_y = pts_y[pt_count - 1];
                    float prev_x = pts_x[pt_count - 2];
                    float prev_y = pts_y[pt_count - 2];

                    float dx = tip_x - prev_x;
                    float dy = tip_y - prev_y;
                    float seg_len = sqrtf(dx * dx + dy * dy);
                    if (seg_len > 0.001f) {
                        ndx_tip = dx / seg_len;
                        ndy_tip = dy / seg_len;
                        has_arrowhead = true;

                        // Shorten the last point so the line ends at the arrowhead base,
                        // but extend slightly into the triangle to prevent an anti-aliasing seam
                        float shorten = fminf(scaled_head, seg_len * 0.9f); // Don't overshoot past the previous point
                        float overlap = fminf(0.5f, shorten * 0.1f);
                        pts_x[pt_count - 1] = tip_x - ndx_tip * (shorten - overlap);
                        pts_y[pt_count - 1] = tip_y - ndy_tip * (shorten - overlap);
                    }
                }

                // Draw polyline (seamless joins, no overlap artifacts at bends)
                if (pt_count >= 2) {
                    ImVec2 polyline_pts[MAX_ARROW_BENDS + 2];
                    for (int p = 0; p < pt_count; p++) {
                        polyline_pts[p] = ImVec2(pts_x[p], pts_y[p]);
                    }
                    draw_list->AddPolyline(polyline_pts, pt_count, arrow_color, ImDrawFlags_None, scaled_thickness);
                }

                // Draw arrowhead triangle extending from the line end to the actual tip
                if (has_arrowhead && pt_count >= 2) {
                    // Restore the actual tip position (the drag point)
                    float actual_tip_x, actual_tip_y;
                    if (elem->pos2.is_set) {
                        actual_tip_x = (elem->pos2.x * t->zoom_level) + t->camera_offset.x;
                        actual_tip_y = (elem->pos2.y * t->zoom_level) + t->camera_offset.y;
                    } else {
                        actual_tip_x = (200.0f * t->zoom_level) + t->camera_offset.x;
                        actual_tip_y = (100.0f * t->zoom_level) + t->camera_offset.y;
                    }

                    // Perpendicular direction for arrowhead width
                    float pdx = -ndy_tip;
                    float pdy = ndx_tip;

                    // Triangle: tip point, and two base corners
                    float base_x = actual_tip_x - ndx_tip * scaled_head;
                    float base_y = actual_tip_y - ndy_tip * scaled_head;
                    ImVec2 p1 = ImVec2(actual_tip_x, actual_tip_y);
                    ImVec2 p2 = ImVec2(base_x + pdx * scaled_head * 0.4f,
                                       base_y + pdy * scaled_head * 0.4f);
                    ImVec2 p3 = ImVec2(base_x - pdx * scaled_head * 0.4f,
                                       base_y - pdy * scaled_head * 0.4f);
                    draw_list->AddTriangleFilled(p1, p2, p3, arrow_color);
                }

                // --- Visual layout dragging ---
                if (t->is_visual_layout_editing) {
                    float handle_size = fmaxf(8.0f, scaled_thickness * 2.0f);

                    // Tail drag handle
                    char drag_id_tail[128];
                    snprintf(drag_id_tail, sizeof(drag_id_tail), "drag_deco_%s_tail", elem->id);
                    handle_visual_layout_dragging(t, drag_id_tail,
                                                  ImVec2(pts_x[0] - handle_size * 0.5f, pts_y[0] - handle_size * 0.5f),
                                                  ImVec2(handle_size, handle_size),
                                                  elem->pos, "Decoration", elem->id, "Tail",
                                                  elem->id);

                    // Bend drag handles
                    for (int b = 0; b < elem->bend_count; b++) {
                        char drag_id_bend[128];
                        snprintf(drag_id_bend, sizeof(drag_id_bend), "drag_deco_%s_bend%d", elem->id, b);
                        char bend_label[32];
                        snprintf(bend_label, sizeof(bend_label), "Bend %d", b + 1);
                        handle_visual_layout_dragging(t, drag_id_bend,
                                                      ImVec2(pts_x[1 + b] - handle_size * 0.5f,
                                                             pts_y[1 + b] - handle_size * 0.5f),
                                                      ImVec2(handle_size, handle_size),
                                                      elem->bends[b], "Decoration", elem->id, bend_label,
                                                      elem->id);
                    }

                    // Tip drag handle (at the actual triangle tip, not the shortened line end)
                    float actual_tip_drag_x = elem->pos2.is_set
                                                  ? (elem->pos2.x * t->zoom_level) + t->camera_offset.x
                                                  : (200.0f * t->zoom_level) + t->camera_offset.x;
                    float actual_tip_drag_y = elem->pos2.is_set
                                                  ? (elem->pos2.y * t->zoom_level) + t->camera_offset.y
                                                  : (100.0f * t->zoom_level) + t->camera_offset.y;
                    char drag_id_tip[128];
                    snprintf(drag_id_tip, sizeof(drag_id_tip), "drag_deco_%s_tip", elem->id);
                    handle_visual_layout_dragging(t, drag_id_tip,
                                                  ImVec2(actual_tip_drag_x - handle_size * 0.5f,
                                                         actual_tip_drag_y - handle_size * 0.5f),
                                                  ImVec2(handle_size, handle_size),
                                                  elem->pos2, "Decoration", elem->id, "Tip",
                                                  elem->id);

                    // Whole-arrow drag handle at center between tail and actual tip
                    float mid_x = (pts_x[0] + actual_tip_drag_x) * 0.5f;
                    float mid_y = (pts_y[0] + actual_tip_drag_y) * 0.5f;
                    float arrow_handle_size = fmaxf(handle_size, scaled_thickness * 3.0f);

                    // Draw midpoint marker
                    float marker_radius = fmaxf(4.0f, scaled_thickness * 0.8f);
                    draw_list->AddCircleFilled(ImVec2(mid_x, mid_y), marker_radius,
                                               IM_COL32(255, 255, 255, 180));
                    draw_list->AddCircle(ImVec2(mid_x, mid_y), marker_radius,
                                         IM_COL32(0, 0, 0, 200), 0, 1.5f);

                    char drag_id_arrow[128];
                    snprintf(drag_id_arrow, sizeof(drag_id_arrow), "drag_deco_%s_arrow", elem->id);

                    ImGui::PushID(drag_id_arrow);
                    ImVec2 arrow_handle_pos = ImVec2(mid_x - arrow_handle_size * 0.5f,
                                                     mid_y - arrow_handle_size * 0.5f);
                    ImGui::SetCursorScreenPos(arrow_handle_pos);
                    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                    ImGui::InvisibleButton("##drag_handle", ImVec2(arrow_handle_size, arrow_handle_size));
                    ImGui::PopItemFlag();

                    bool is_arrow_dragging = ImGui::IsItemActive() &&
                                             ImGui::IsMouseDragging(ImGuiMouseButton_Left);
                    bool is_arrow_hovered = ImGui::IsItemHovered();
                    bool is_arrow_just_clicked = ImGui::IsItemActivated();

                    // Register all points for selection
                    s_visual_layout_items.push_back({
                        arrow_handle_pos, ImVec2(arrow_handle_size, arrow_handle_size), &elem->pos
                    });
                    s_visual_layout_items.push_back({
                        arrow_handle_pos, ImVec2(arrow_handle_size, arrow_handle_size), &elem->pos2
                    });
                    for (int b = 0; b < elem->bend_count; b++) {
                        s_visual_layout_items.push_back({
                            arrow_handle_pos, ImVec2(arrow_handle_size, arrow_handle_size), &elem->bends[b]
                        });
                    }

                    if (is_arrow_hovered || ImGui::IsItemActive()) {
                        t->visual_item_interacted_this_frame = true;
                    }

                    // Click-to-select for whole-arrow drag
                    if (is_arrow_just_clicked) {
                        ImGuiIO &click_io = ImGui::GetIO();
                        bool ctrl_held = click_io.KeyCtrl;
                        bool any_point_selected = s_visual_selected_items.count(&elem->pos) > 0 ||
                                                  s_visual_selected_items.count(&elem->pos2) > 0;
                        t->visual_deselect_candidate = nullptr;
                        if (ctrl_held) {
                            // Ctrl+Click: toggle all arrow points in the selection
                            if (any_point_selected) {
                                s_visual_selected_items.erase(&elem->pos);
                                s_visual_selected_items.erase(&elem->pos2);
                                for (int b = 0; b < elem->bend_count; b++) {
                                    s_visual_selected_items.erase(&elem->bends[b]);
                                }
                            } else {
                                s_visual_selected_items.insert(&elem->pos);
                                s_visual_selected_items.insert(&elem->pos2);
                                for (int b = 0; b < elem->bend_count; b++) {
                                    s_visual_selected_items.insert(&elem->bends[b]);
                                }
                            }
                        } else if (!any_point_selected) {
                            s_visual_selected_items.clear();
                            s_visual_selected_items.insert(&elem->pos);
                            s_visual_selected_items.insert(&elem->pos2);
                            for (int b = 0; b < elem->bend_count; b++) {
                                s_visual_selected_items.insert(&elem->bends[b]);
                            }
                        } else {
                            // Already selected (without Ctrl): a plain click on release deselects it.
                            t->visual_deselect_candidate = &elem->pos;
                        }

                        // Signal the editor to select this decoration
                        strncpy(t->visual_drag_root_name, elem->id, sizeof(t->visual_drag_root_name) - 1);
                        t->visual_drag_root_name[sizeof(t->visual_drag_root_name) - 1] = '\0';
                        strncpy(t->visual_drag_goal_type, "Decoration", sizeof(t->visual_drag_goal_type) - 1);
                        t->visual_drag_goal_type[sizeof(t->visual_drag_goal_type) - 1] = '\0';
                        t->visual_drag_child_root_name[0] = '\0';
                        t->visual_layout_just_clicked = true;
                    }

                    // Plain click (no drag) on an already-selected arrow deselects all its points.
                    if (ImGui::IsItemDeactivated()) {
                        if (t->visual_deselect_candidate == &elem->pos &&
                            !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left)) {
                            s_visual_selected_items.erase(&elem->pos);
                            s_visual_selected_items.erase(&elem->pos2);
                            for (int b = 0; b < elem->bend_count; b++) {
                                s_visual_selected_items.erase(&elem->bends[b]);
                            }
                        }
                        t->visual_deselect_candidate = nullptr;
                    }

                    if (is_arrow_dragging) {
                        ImGuiIO &io = ImGui::GetIO();

                        strncpy(t->visual_drag_root_name, elem->id, sizeof(t->visual_drag_root_name) - 1);
                        t->visual_drag_root_name[sizeof(t->visual_drag_root_name) - 1] = '\0';
                        strncpy(t->visual_drag_goal_type, "Decoration", sizeof(t->visual_drag_goal_type) - 1);
                        t->visual_drag_goal_type[sizeof(t->visual_drag_goal_type) - 1] = '\0';
                        t->visual_drag_child_root_name[0] = '\0';

                        // Init any unset positions
                        if (!elem->pos.is_set) {
                            elem->pos.is_set = true;
                            elem->pos.x = roundf((pts_x[0] - t->camera_offset.x) / t->zoom_level);
                            elem->pos.y = roundf((pts_y[0] - t->camera_offset.y) / t->zoom_level);
                        }
                        if (!elem->pos2.is_set) {
                            elem->pos2.is_set = true;
                            elem->pos2.x = roundf((pts_x[pt_count - 1] - t->camera_offset.x) / t->zoom_level);
                            elem->pos2.y = roundf((pts_y[pt_count - 1] - t->camera_offset.y) / t->zoom_level);
                        }

                        float dxm = io.MouseDelta.x / t->zoom_level;
                        float dym = io.MouseDelta.y / t->zoom_level;

                        // Move all arrow points
                        elem->pos.x = fminf(fmaxf(roundf(elem->pos.x + dxm), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                        elem->pos.y = fminf(fmaxf(roundf(elem->pos.y + dym), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                        elem->pos2.x = fminf(fmaxf(roundf(elem->pos2.x + dxm), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                        elem->pos2.y = fminf(fmaxf(roundf(elem->pos2.y + dym), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                        for (int b = 0; b < elem->bend_count; b++) {
                            if (!elem->bends[b].is_set) {
                                elem->bends[b].is_set = true;
                            }
                            elem->bends[b].x = fminf(fmaxf(roundf(elem->bends[b].x + dxm), -MANUAL_POS_MAX),
                                                     MANUAL_POS_MAX);
                            elem->bends[b].y = fminf(fmaxf(roundf(elem->bends[b].y + dym), -MANUAL_POS_MAX),
                                                     MANUAL_POS_MAX);
                        }

                        // Multi-drag: move all other selected items
                        bool arrow_is_selected = s_visual_selected_items.count(&elem->pos) > 0 ||
                                                 s_visual_selected_items.count(&elem->pos2) > 0;
                        if (arrow_is_selected) {
                            for (ManualPos *sel_pos: s_visual_selected_items) {
                                if (sel_pos == &elem->pos || sel_pos == &elem->pos2) continue;
                                bool is_own_bend = false;
                                for (int b = 0; b < elem->bend_count; b++) {
                                    if (sel_pos == &elem->bends[b]) {
                                        is_own_bend = true;
                                        break;
                                    }
                                }
                                if (is_own_bend) continue;
                                // Keep still-automatic children automatic when an ancestor is selected.
                                if (!sel_pos->is_set && visual_pos_has_selected_ancestor(sel_pos)) continue;
                                init_unset_pos_from_screen(sel_pos, t->zoom_level, t->camera_offset);
                                sel_pos->x = fminf(fmaxf(roundf(sel_pos->x + dxm), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                                sel_pos->y = fminf(fmaxf(roundf(sel_pos->y + dym), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                            }
                        }

                        t->visual_layout_just_dragged = true;
                        SDL_SetAtomicInt(&g_templates_changed, 1);
                    }

                    // Tooltip
                    if (is_arrow_hovered || is_arrow_dragging) {
                        if (is_arrow_hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
                        char tooltip[512];
                        if (is_arrow_dragging) {
                            snprintf(tooltip, sizeof(tooltip),
                                     "Decoration: \"%s\" - Arrow\n\n"
                                     "Tail:  X: %.0f   Y: %.0f\n"
                                     "Tip:   X: %.0f   Y: %.0f",
                                     elem->id,
                                     elem->pos.x, elem->pos.y,
                                     elem->pos2.x, elem->pos2.y);
                        } else {
                            snprintf(tooltip, sizeof(tooltip),
                                     "Decoration: \"%s\" - Arrow\n\n"
                                     "Tail:  X: %.0f   Y: %.0f\n"
                                     "Tip:   X: %.0f   Y: %.0f\n"
                                     "Drag to reposition entire arrow.\n"
                                     "Arrow keys nudge the selection by 1 pixel.",
                                     elem->id,
                                     elem->pos.x, elem->pos.y,
                                     elem->pos2.x, elem->pos2.y);
                        }
                        ImGui::SetTooltip("%s", tooltip);
                    }
                    ImGui::PopID();
                }
                break;
            }
        }
    }
}

// Recomputes a stat category's cached completion after its own flag or its criteria were changed.
static void sweep_refresh_stat_category(TrackableCategory *cat) {
    if (!cat) return;
    cat->completed_criteria_count = 0;
    for (int k = 0; k < cat->criteria_count; ++k) {
        if (cat->criteria[k] && cat->criteria[k]->done) cat->completed_criteria_count++;
    }
    bool all_children_done = (cat->criteria_count > 0 && cat->completed_criteria_count >= cat->criteria_count);
    cat->done = cat->is_manually_completed || all_children_done;
}

/**
 * @brief Applies one entry of a completion sweep, taking the same route a click on that checkbox would.
 *
 * A receiver asks the host, a host mutates its own view and queues the write, and singleplayer writes
 * straight into the template data. Only entries that disagree with want_on are handed here, which is
 * what makes COOP_MOD_TOGGLE (the only action the protocol carries) land on the intended state.
 *
 * The persist step is deliberately left out: a sweep can cover hundreds of goals, and the per-click
 * path's settings_save + broadcast per goal would rewrite the whole file that many times. The caller
 * does it once after the whole sweep instead.
 *
 * @return True when the change was made locally and still needs persisting by the caller.
 */
static bool sweep_apply_target(Tracker *t, const AppSettings *settings, const SweepTarget &target, bool want_on) {
    bool rcv_in_lobby = (settings->network_mode == NETWORK_RECEIVER &&
                         g_coop_ctx && coop_net_get_state(g_coop_ctx) == COOP_NET_CONNECTED);
    bool allow_any = (target.kind == SWEEP_TARGET_CUSTOM_GOAL)
                         ? (settings->coop_custom_goal_mode == COOP_CUSTOM_ANY_PLAYER)
                         : (settings->coop_stat_checkbox == COOP_STAT_CHECKBOX_ANY_PLAYER);
    bool rcv_can_send = rcv_in_lobby && (allow_any || tracker_view_is_own_uuid(t, settings));

    CoopCustomGoalModMsg mod = {};
    const char *goal_root = (target.kind == SWEEP_TARGET_STAT_PARENT)
                                ? target.cat->root_name
                                : target.item->root_name;
    snprintf(mod.goal_root_name, sizeof(mod.goal_root_name), "%s", goal_root);
    if (target.kind == SWEEP_TARGET_SUB_STAT) {
        snprintf(mod.parent_root_name, sizeof(mod.parent_root_name), "%s", target.cat->root_name);
    } else {
        mod.parent_root_name[0] = '\0';
    }
    mod.action = COOP_MOD_TOGGLE;
    snprintf(mod.source_uuid, sizeof(mod.source_uuid), "%s", settings->local_player.uuid);

    if (rcv_can_send) {
        coop_net_send_custom_goal_mod(g_coop_ctx, &mod);
        tracker_apply_mod_to_view(t, &mod);
        tracker_pending_mod_register(mod.parent_root_name, mod.goal_root_name, 2000);
        return false;
    }
    if (settings->network_mode == NETWORK_HOST && g_coop_ctx &&
        coop_net_get_state(g_coop_ctx) == COOP_NET_LISTENING) {
        tracker_apply_mod_to_view(t, &mod);
        tracker_queue_host_mod(&mod);
        return false;
    }

    // Singleplayer: write straight into the template data, mirroring the per-checkbox handlers.
    switch (target.kind) {
        case SWEEP_TARGET_CUSTOM_GOAL: {
            TrackableItem *item = target.item;
            item->is_manually_completed = want_on;
            if (item->is_manually_completed) {
                item->done = true;
            } else {
                item->done = (item->linked_goal_count > 0 &&
                              check_linked_goals_satisfied(t->template_data, item->linked_goals,
                                                           item->linked_goal_count, item->linked_goal_mode));
            }
            // Infinite counters keep their running total; simple toggles mirror it so they still
            // round-trip through the legacy boolean schema.
            if (item->goal != -1) item->progress = item->done ? 1 : 0;
            break;
        }
        case SWEEP_TARGET_SUB_STAT: {
            TrackableItem *crit = target.item;
            crit->is_manually_completed = want_on;
            bool crit_naturally_done = (crit->goal > 0 && crit->progress >= crit->goal);
            crit->done = crit->is_manually_completed || crit_naturally_done;
            sweep_refresh_stat_category(target.cat);
            break;
        }
        case SWEEP_TARGET_STAT_PARENT: {
            TrackableCategory *cat = target.cat;
            cat->is_manually_completed = want_on;
            // A simple stat hides its single criterion behind the parent and shares one override
            // entry with it, so the child has to follow or the parent still renders as complete.
            if (cat->criteria_count == 1 && cat->criteria[0]) {
                cat->criteria[0]->is_manually_completed = cat->is_manually_completed;
            }
            for (int j = 0; j < cat->criteria_count; ++j) {
                TrackableItem *crit = cat->criteria[j];
                if (!crit) continue;
                bool crit_naturally_done = (crit->goal > 0 && crit->progress >= crit->goal);
                crit->done = cat->is_manually_completed || crit->is_manually_completed || crit_naturally_done;
            }
            sweep_refresh_stat_category(cat);
            break;
        }
    }
    return true;
}

static void tracker_reset_camera(Tracker *t) {
    t->camera_offset = ImVec2(0.0f, 0.0f);
    t->zoom_level = 1.0f;
    t->layout_locked = false;
}

// The tooltip of a control in the bar below the map or its View menu. The settings search lists these
// controls by the same text. `locked` picks the text shown while the Visual Layout Editor locks it.
static void tracker_control_tooltip(TrackerControl control, const AppSettings *settings, bool locked, char *buf,
                                    size_t buf_size) {
    char hotkey[96];
    buf[0] = '\0';
    switch (control) {
        case TRACKER_CONTROL_SEARCH:
            // Only for the settings search: the search box itself has a longer tooltip with a keyword list.
            snprintf(buf, buf_size,
                     "Search for goals by name, root name, icon path, or description (case-insensitive).\n"
                     "You can also use Ctrl + F (or Cmd + F on macOS).\n"
                     "Hover the search box for all of its indicator keywords.");
            break;
        case TRACKER_CONTROL_VIEW:
            snprintf(buf, buf_size,
                     "How the map is shown: Zoom, Reset Camera, the camera and\n"
                     "layout locks, Manual Layout and Goal Visibility.\n"
                     "Reset Camera, the locks and Manual Layout also have shortcuts (Settings > Hotkeys),\n"
                     "which open this menu so you can see what changed.");
            break;
        case TRACKER_CONTROL_ZOOM:
            snprintf(buf, buf_size,
                     "Zoom level of the tracker map, between %.1fx and %.0fx.\n"
                     "Drag for a rough value, or Ctrl + click (Cmd on macOS) to type an exact one.\n"
                     "The mouse wheel over the map does the same thing around the cursor,\n"
                     "unless 'Lock Camera' is on.\n"
                     "The default pixel font is only pixel-sharp when zoom times font size is a whole\n"
                     "multiple of 16, so type exactly 1x, 2x or 3x here with the default 16 pt font.",
                     TRACKER_ZOOM_MIN, TRACKER_ZOOM_MAX);
            break;
        case TRACKER_CONTROL_RESET_CAMERA:
            app_hotkey_display_label(&settings->app_hotkeys[APP_HOTKEY_RESET_CAMERA], hotkey, sizeof(hotkey));
            snprintf(buf, buf_size,
                     "Resets camera position and zoom level to their defaults.\n"
                     "Also unlocks the layout. A locked camera stays locked,\n"
                     "since this button is a deliberate action rather than a stray scroll.\n"
                     "Hotkey: %s (configurable in Settings > Hotkeys), only while the camera is unlocked.",
                     hotkey);
            break;
        case TRACKER_CONTROL_LOCK_CAMERA:
            app_hotkey_display_label(&settings->app_hotkeys[APP_HOTKEY_LOCK_CAMERA], hotkey, sizeof(hotkey));
            snprintf(buf, buf_size,
                     "Ignores mouse wheel zooming and right/middle mouse dragging on the map,\n"
                     "so a view you have set up cannot be nudged out of place by accident.\n"
                     "The Zoom slider and Reset Camera above still work.\n"
                     "Hotkey: %s (configurable in Settings > Hotkeys).", hotkey);
            break;
        case TRACKER_CONTROL_LOCK_LAYOUT:
            app_hotkey_display_label(&settings->app_hotkeys[APP_HOTKEY_LOCK_LAYOUT], hotkey, sizeof(hotkey));
            snprintf(buf, buf_size,
                     "Prevents the layout from rearranging when zooming or resizing the window.\n"
                     "Adjusting the window width gives more control over\n"
                     "the exact amount of goals displayed per row.\n"
                     "Hotkey: %s (configurable in Settings > Hotkeys).\n\n"
                     "This is about the automatic grid, so it applies to the whole map in\n"
                     "'Auto Layout'. In 'Manual Layout' it only affects the goals that have no\n"
                     "position of their own, the ones pushed into the grid to the right of\n"
                     "everything you placed by hand.", hotkey);
            break;
        case TRACKER_CONTROL_SELECTION_RECT:
            if (locked) {
                snprintf(buf, buf_size,
                         "Locked while the Visual Layout Editor is active.\n"
                         "The editor has its own selection rectangle, which is always available.");
                break;
            }
            app_hotkey_display_label(&settings->app_hotkeys[APP_HOTKEY_TOGGLE_SWEEP], hotkey, sizeof(hotkey));
            snprintf(buf, buf_size,
                     "Left-drag across empty map to draw a rectangle that checks or unchecks\n"
                     "every manual checkbox it covers at once. Mostly unchecked boxes get\n"
                     "checked, mostly checked ones get unchecked.\n"
                     "Hotkey: %s (configurable in Settings > Hotkeys).", hotkey);
            break;
        case TRACKER_CONTROL_MANUAL_LAYOUT:
            if (locked) {
                snprintf(buf, buf_size,
                         "Locked while the Visual Layout Editor is active.\n"
                         "The editor requires 'Manual Layout' to stay enabled.");
                break;
            }
            app_hotkey_display_label(&settings->app_hotkeys[APP_HOTKEY_TOGGLE_MANUAL_LAYOUT], hotkey, sizeof(hotkey));
            snprintf(buf, buf_size,
                     "Toggles between procedural 'Auto Layout' and 'Manual Layout'.\n"
                     "Any non-manually placed goals get pushed to the right.\n"
                     "Repositioning for the manual layout is done through the\n"
                     "Template Editor's Visual Layout Editor.\n"
                     "Hotkey: %s (configurable in Settings > Hotkeys).", hotkey);
            break;
        case TRACKER_CONTROL_VISIBILITY:
            if (locked) {
                snprintf(buf, buf_size,
                         "Goal Visibility Mode\n"
                         "Locked while the Visual Layout Editor is active.\n"
                         "Every goal is forced visible (Show All) so you can\n"
                         "reposition them, regardless of completion or hidden status.\n"
                         "Close the Visual Layout Editor to change this again.");
                break;
            }
            snprintf(buf, buf_size,
                     "Goal Visibility Mode\n"
                     "Quick switch for the mode + invert combo.\n\n"
                     " - Hide All Completed: hides completed AND template-hidden goals.\n"
                     " - Hide All Incomplete (Inverted): hides incomplete goals instead.\n"
                     " - Hide Template-Hidden Only: hides only template-hidden goals.\n"
                     " - Hide Template-Hidden (Inverted): same, but greys/fades incomplete goals.\n"
                     " - Show All: nothing is hidden.\n"
                     " - Show All (Inverted): nothing is hidden, but incomplete goals are greyed/faded.\n"
                     " - Show Only Incomplete: hides completed goals and shows every incomplete one,\n"
                     "   including template-hidden goals.\n"
                     " - Show Only Completed: the reverse, only completed goals are shown,\n"
                     "   including template-hidden ones.\n\n"
                     "Changing this saves immediately and does not restart the overlay.");
            break;
        case TRACKER_CONTROL_SETTINGS:
            snprintf(buf, buf_size,
                     "Opens or closes the settings window, just like pressing ESC.\n"
                     "It stays open while it needs a valid saves path or your account setup.");
            break;
        case TRACKER_CONTROL_NOTES:
            app_hotkey_display_label(&settings->app_hotkeys[APP_HOTKEY_TOGGLE_NOTES], hotkey, sizeof(hotkey));
            snprintf(buf, buf_size,
                     "Notes Window\n"
                     "--------------------------------\n"
                     "Toggles a persistent text editor for keeping notes.\n"
                     "Hotkey: %s (configurable in Settings > Hotkeys).\n"
                     "The system has two modes, configurable inside the window:\n\n"
                     " - Per-World (Default): Notes are saved for each world individually.\n"
                     "   The last 32 worlds are remembered.\n"
                     " - Per-Template: Notes are shared for the currently loaded template permanently.\n\n"
                     "--------------------------------\n"
                     "The window's size and position are remembered across sessions.\n"
                     "Anything you type is immediately saved.\n"
                     "Hotkeys are disabled while typing in the notes window.\n"
                     "The maximum note size is 64KB.", hotkey);
            break;
        default:
            break;
    }
}

// END OF STATIC FUNCTIONS ------------------------------------

void tracker_add_search_controls(const Tracker *t, const AppSettings *settings) {
    settings_search_clear_tracker_controls();
    if (!t || !t->template_data) return; // the control bar isn't drawn without a template

    static const struct {
        TrackerControl control;
        const char *place;
        const char *label;
        const char *keywords;
    } controls[] = {
        {TRACKER_CONTROL_SEARCH, "Tracker", "Search", ""},
        {TRACKER_CONTROL_VIEW, "Tracker", "View", ""},
        {TRACKER_CONTROL_VISIBILITY, "Tracker > View", "Goal Visibility", "Goal Hiding Mode"},
        {TRACKER_CONTROL_ZOOM, "Tracker > View", "Zoom", ""},
        {TRACKER_CONTROL_RESET_CAMERA, "Tracker > View", "Reset Camera", ""},
        {TRACKER_CONTROL_LOCK_CAMERA, "Tracker > View", "Lock Camera", ""},
        {TRACKER_CONTROL_LOCK_LAYOUT, "Tracker > View", "Lock Layout", ""},
        {TRACKER_CONTROL_SELECTION_RECT, "Tracker > View", "Selection Rectangle", ""},
        {TRACKER_CONTROL_MANUAL_LAYOUT, "Tracker > View", "Manual Layout", ""},
        {TRACKER_CONTROL_SETTINGS, "Tracker", "Settings", ""},
        {TRACKER_CONTROL_NOTES, "Tracker", "Notes", ""},
    };
    for (const auto &c: controls) {
        char tooltip[1280];
        tracker_control_tooltip(c.control, settings, false, tooltip, sizeof(tooltip));
        settings_search_add_tracker_control(c.control, c.place, c.label, tooltip, c.keywords);
    }
}

// Animate overlay, display more than just advancements
void tracker_render_gui(Tracker *t, AppSettings *settings) {
    if (!t || !t->template_data) return;

    if (settings->print_debug_status) {
        // Add this line to show the ImGui Metrics Window
        ImGui::ShowMetricsWindow();
    }

    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize));
    ImGui::Begin("TrackerMap", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoBringToFrontOnFocus);

    // Push the tracker font
    if (t->tracker_font) {
        ImGui::PushFont(t->tracker_font);
    }

    // Reset the hover flag at the START of the frame, used for scrollable lists
    t->is_hovering_scrollable_list = false;

    // Block map interactions (checkbox toggles, list scrolling) when another window is in front of the
    // cursor. TrackerMap is a full-screen NoBringToFrontOnFocus window pinned at the back, so it is only
    // the hovered window when nothing (settings/editor/welcome/updater/info/controls/notes) sits over it.
    t->map_interactions_blocked = !ImGui::IsWindowHovered();

    // Keyboard focus gate for the SPACE hotkey. Settings and the template editor live in this same SDL
    // window, so window-level focus is not enough: SPACE also activates whatever widget keyboard nav has
    // selected there. Treat "nothing focused" as the tracker view, then OR in the tracker's own windows.
    ImGuiContext *imgui_ctx = ImGui::GetCurrentContext();
    t->tracker_view_focused = (imgui_ctx && imgui_ctx->NavWindow == nullptr);
    t->tracker_view_focused |= ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

    // Snapshot the previous frame's item list (complete) for lookups during multi-drag,
    // then clear the current list so it can be rebuilt as items render this frame.
    s_visual_layout_items_prev.swap(s_visual_layout_items);
    s_visual_layout_items.clear();
    s_visual_parent_map_prev.swap(s_visual_parent_map);
    s_visual_parent_map.clear();
    t->visual_item_interacted_this_frame = false;
    t->visual_autopan_drag_pos = nullptr;

    // Manual-completion checkboxes re-register themselves as they draw, so the sweep always works
    // off this frame's real positions rather than a stale list.
    s_sweep_targets.clear();

    // This is the starting Y position for all rendering.
    // Each section will render itself and update this value for the next section.
    float current_y = 50.0f;

    // Get the current game version
    MC_Version version = settings_get_version_from_string(settings->version_str);

    // Create separate vectors for advancements and recipes
    std::vector<TrackableCategory *> advancements_only;
    std::vector<TrackableCategory *> recipes_only;
    if (t->template_data) {
        for (int i = 0; i < t->template_data->advancement_count; ++i) {
            TrackableCategory *item = t->template_data->advancements[i];
            if (item) {
                if (item->is_recipe) {
                    recipes_only.push_back(item);
                } else {
                    advancements_only.push_back(item);
                }
            }
        }
    }

    std::vector<TrackableCategory *> stats_only;
    std::vector<TrackableCategory *> post_run_stats_only;
    if (t->template_data) {
        for (int i = 0; i < t->template_data->stat_count; ++i) {
            TrackableCategory *item = t->template_data->stats[i];
            if (!item) continue;
            if (item->is_post_run) post_run_stats_only.push_back(item);
            else stats_only.push_back(item);
        }
    }

    // Build search-linked sets for counter/header search propagation
    build_search_linked_sets(t);

    //  Render All Sections in User-Defined Order
    for (int i = 0; i < SECTION_COUNT; ++i) {
        auto section_id = (TrackerSection) settings->section_order[i];
        switch (section_id) {
            case SECTION_COUNTERS:
                render_counter_goals_section(t, settings, current_y, "Counters");
                break;
            case SECTION_ADVANCEMENTS: {
                const char *title = (version <= MC_VERSION_1_11_2) ? "Achievements" : "Advancements";
                render_trackable_category_section(t, settings, current_y, advancements_only.data(),
                                                  advancements_only.size(), title, false, version);
                break;
            }
            case SECTION_RECIPES:
                // Only render if the version is modern and there are recipes to show
                if (version >= MC_VERSION_1_12 && !recipes_only.empty()) {
                    render_trackable_category_section(t, settings, current_y, recipes_only.data(),
                                                      recipes_only.size(), "Recipes", false, version);
                }
                break;
            case SECTION_UNLOCKS:
                render_simple_item_section(t, settings, current_y, t->template_data->unlocks,
                                           t->template_data->unlock_count,
                                           "Unlocks");
                break;
            case SECTION_STATS:
                render_trackable_category_section(t, settings, current_y, stats_only.data(),
                                                  (int) stats_only.size(), "Statistics", true, version);
                break;
            case SECTION_POST_RUN_STATS:
                if (!post_run_stats_only.empty()) {
                    render_trackable_category_section(t, settings, current_y, post_run_stats_only.data(),
                                                      (int) post_run_stats_only.size(), "Post-Run Statistics",
                                                      true, version);
                }
                break;
            case SECTION_CUSTOM:
                render_custom_goals_section(t, settings, current_y, "Custom Goals");
                break;
            case SECTION_MULTISTAGE:
                render_multistage_goals_section(t, settings, current_y, "Multi-Stage Goals");
                break;
            case SECTION_COUNT:
                // Should not happen
                break;
        }
    }

    // Render decorations (text headers, lines, arrows) - only visible in manual layout mode
    render_decorations(t, settings);

    render_custom_goal_value_popup(t, settings);

    // --- Visual Layout Multi-Select ---
    if (t->is_visual_layout_editing && settings->use_manual_layout) {
        // Draw selection visuals on the TrackerMap window's draw list (not the foreground one) so they
        // sit at the same depth as the goals themselves. TrackerMap uses NoBringToFrontOnFocus and
        // stays at the back, so the outlines render behind the editor/settings windows instead of
        // piercing through them.
        ImDrawList *sel_draw_list = ImGui::GetWindowDrawList();

        // Honor a clear request from the template editor (after appending linked goals).
        if (s_visual_clear_selection_requested) {
            s_visual_selected_items.clear();
            s_visual_clear_selection_requested = false;
        }

        // After a template reload reallocated every ManualPos, rebuild the selection from the keys
        // captured before the reload, matching them to this frame's fresh pointers. Items whose goal
        // no longer exists are simply dropped (instead of leaving a stale pointer that could collide
        // with an unrelated goal). s_visual_layout_items is fully built by this point in the frame.
        if (s_visual_remap_after_reload) {
            s_visual_selected_items.clear();
            for (const auto &item: s_visual_layout_items) {
                if (!item.key.empty() && s_visual_selected_keys_pending.count(item.key) > 0) {
                    s_visual_selected_items.insert(item.pos);
                }
            }
            s_visual_selected_keys_pending.clear();
            s_visual_remap_after_reload = false;
            s_visual_selection_restore_requested = false;
        }

        // A Copy asked for its duplicates to be selected. They exist as soon as the map has reloaded,
        // which is this frame, so the selection moves off the originals and onto the new goals. Runs
        // after the remap above on purpose: the request is newer than the selection it replaces.
        if (!s_visual_pending_selection.empty()) {
            std::unordered_set<ManualPos *> matched;
            for (const auto &item: s_visual_layout_items) {
                for (const auto &wanted: s_visual_pending_selection) {
                    if (item.is_decoration != wanted.is_decoration) continue;
                    // Every point of a decoration (both ends and each bend) carries its id, so
                    // matching on that alone selects the whole thing.
                    bool same = item.is_decoration
                                    ? strcmp(item.link.root_name, wanted.link.root_name) == 0
                                    : (item.linkable && visual_link_same(item.link, wanted.link));
                    if (same) {
                        matched.insert(item.pos);
                        break;
                    }
                }
            }
            // Only give up the current selection once the new goals are actually on the map, so a
            // request that arrives a frame early doesn't leave the user with nothing selected.
            if (!matched.empty()) {
                s_visual_selected_items = matched;
                s_visual_pending_selection.clear();
            }
        }

        // Draw highlight around selected items, and collect their stable keys on the way: this is
        // the one point in the frame where s_visual_layout_items is complete, and the template
        // editor's undo history needs the selection in a form that survives a reload.
        s_visual_selected_keys_current.clear();
        for (const auto &item: s_visual_layout_items) {
            if (s_visual_selected_items.count(item.pos) > 0) {
                if (!item.key.empty()) s_visual_selected_keys_current.push_back(item.key);
                ImVec2 p_min = item.screen_pos;
                ImVec2 p_max = ImVec2(p_min.x + item.size.x, p_min.y + item.size.y);
                sel_draw_list->AddRect(p_min, p_max,
                                       IM_COL32(settings->text_color.r, settings->text_color.g,
                                                settings->text_color.b, 180),
                                       2.0f, 0, 2.0f);
            }
        }
        // Sorted so two captures of the same selection compare equal, which is what lets the
        // history tell a real selection change from the map merely re-registering its items.
        std::sort(s_visual_selected_keys_current.begin(), s_visual_selected_keys_current.end());

        // Keyboard movement collected by the event handler this frame (nudge and move hotkeys).
        // Goal hotkeys are already gated off in layout editing, so bound keys won't double-fire.
        {
            float nudge_x = t->pending_visual_move_x;
            float nudge_y = t->pending_visual_move_y;
            t->pending_visual_move_x = 0.0f;
            t->pending_visual_move_y = 0.0f;

            if (!s_visual_selected_items.empty() && (nudge_x != 0.0f || nudge_y != 0.0f)) {
                for (ManualPos *sel_pos: s_visual_selected_items) {
                    // Keep still-automatic children automatic when an ancestor is selected.
                    if (!sel_pos->is_set && visual_pos_has_selected_ancestor(sel_pos)) continue;
                    init_unset_pos_from_screen(sel_pos, t->zoom_level, t->camera_offset);
                    sel_pos->x = fminf(fmaxf(roundf(sel_pos->x + nudge_x), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                    sel_pos->y = fminf(fmaxf(roundf(sel_pos->y + nudge_y), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                }
                t->visual_layout_just_dragged = true;
                SDL_SetAtomicInt(&g_templates_changed, 1);
            }
        }

        // Snapshot items that were selected before the rectangle started (for Ctrl+Drag additive mode)
        static std::unordered_set<ManualPos *> s_pre_rect_selected_items;

        // Selection rectangle logic
        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_None)) {
            // Start selection rectangle on left-click if no item was interacted with
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !t->visual_item_interacted_this_frame) {
                t->visual_select_rect_active = true;
                t->visual_select_rect_start = ImGui::GetMousePos();
                // Ctrl+Drag: keep existing selection to add to it; normal drag: clear
                if (!ImGui::GetIO().KeyCtrl) {
                    s_visual_selected_items.clear();
                }
                s_pre_rect_selected_items = s_visual_selected_items;
            }
        }

        // Draw and finalize selection rectangle
        if (t->visual_select_rect_active) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                ImVec2 mouse_pos = ImGui::GetMousePos();
                ImVec2 rect_min = ImVec2(fminf(t->visual_select_rect_start.x, mouse_pos.x),
                                         fminf(t->visual_select_rect_start.y, mouse_pos.y));
                ImVec2 rect_max = ImVec2(fmaxf(t->visual_select_rect_start.x, mouse_pos.x),
                                         fmaxf(t->visual_select_rect_start.y, mouse_pos.y));

                // Draw the selection rectangle
                sel_draw_list->AddRectFilled(rect_min, rect_max,
                                             IM_COL32(settings->text_color.r, settings->text_color.g,
                                                      settings->text_color.b, 40));
                sel_draw_list->AddRect(rect_min, rect_max,
                                       IM_COL32(settings->text_color.r, settings->text_color.g,
                                                settings->text_color.b, 150),
                                       0.0f, 0, 1.5f);

                // Live-update selection as rectangle is drawn
                // Start from the pre-rect snapshot (preserves Ctrl+Drag additive selection)
                s_visual_selected_items = s_pre_rect_selected_items;
                for (const auto &item: s_visual_layout_items) {
                    ImVec2 item_anchor = get_anchor_screen_pos(item.pos->anchor, item.screen_pos, item.size);
                    if (item_anchor.x >= rect_min.x && item_anchor.x <= rect_max.x &&
                        item_anchor.y >= rect_min.y && item_anchor.y <= rect_max.y) {
                        s_visual_selected_items.insert(item.pos);
                    }
                }
            } else {
                // Mouse released — finalize selection
                t->visual_select_rect_active = false;
            }
        }

        if (t->visual_select_all_pressed && !t->visual_select_rect_active) {
            for (const auto &item: s_visual_layout_items) {
                s_visual_selected_items.insert(item.pos);
            }
        }
        t->visual_select_all_pressed = false;

        // Rebuild the deduplicated linkable-goal identities for the template editor.
        s_visual_selected_goals.clear();
        for (const auto &item: s_visual_layout_items) {
            if (!item.linkable || s_visual_selected_items.count(item.pos) == 0) continue;
            bool already = false;
            for (const auto &g: s_visual_selected_goals) {
                if (visual_link_same(g, item.link)) {
                    already = true;
                    break;
                }
            }
            if (!already) s_visual_selected_goals.push_back(item.link);
        }

        // --- Selection hotkeys ---
        // Only the identity of the selection is collected here. The template editor holds the copy
        // of the template that gets saved, so it carries the change out; a request that is still
        // pending is left alone rather than overwritten.
        VisualEditRequest pressed_request = VISUAL_EDIT_NONE;
        if (t->visual_toggle_layout_hidden_pressed) pressed_request = VISUAL_EDIT_TOGGLE_LAYOUT_HIDDEN;
        else if (t->visual_toggle_goal_hidden_pressed) pressed_request = VISUAL_EDIT_TOGGLE_GOAL_HIDDEN;
        else if (t->visual_toggle_manual_pos_pressed) pressed_request = VISUAL_EDIT_TOGGLE_MANUAL_POS;
        else if (t->visual_delete_pressed) pressed_request = VISUAL_EDIT_DELETE;
        else if (t->visual_copy_pressed) pressed_request = VISUAL_EDIT_COPY;

        if (pressed_request != VISUAL_EDIT_NONE &&
            s_visual_edit_request == VISUAL_EDIT_NONE && !s_visual_selected_items.empty()) {
            // Only delete and copy reach decorations; the visibility and position checkboxes don't exist there.
            bool decorations_included = (pressed_request == VISUAL_EDIT_DELETE ||
                                         pressed_request == VISUAL_EDIT_COPY);
            s_visual_edit_items.clear();
            for (const auto &item: s_visual_layout_items) {
                if (s_visual_selected_items.count(item.pos) == 0) continue;
                if (!item.linkable && !(decorations_included && item.is_decoration)) continue;
                VisualEditItem entry = {};
                entry.link = item.link;
                snprintf(entry.element, sizeof(entry.element), "%s", item.element.c_str());
                entry.is_decoration = item.is_decoration;
                s_visual_edit_items.push_back(entry);
            }
            if (!s_visual_edit_items.empty()) s_visual_edit_request = pressed_request;
        }
        t->visual_toggle_layout_hidden_pressed = false;
        t->visual_toggle_goal_hidden_pressed = false;
        t->visual_toggle_manual_pos_pressed = false;
        t->visual_delete_pressed = false;
        t->visual_copy_pressed = false;

        // Clear selection when visual editing is disabled
    } else if (!t->is_visual_layout_editing && !s_visual_selected_items.empty()) {
        s_visual_selected_items.clear();
        s_visual_selected_goals.clear();
        t->visual_select_rect_active = false;
    } else if (!t->is_visual_layout_editing) {
        s_visual_selected_goals.clear();
    }

    // Input collected right before layout editing stopped has nothing left to act on.
    if (!t->is_visual_layout_editing) {
        t->pending_visual_move_x = 0.0f;
        t->pending_visual_move_y = 0.0f;
        t->visual_toggle_layout_hidden_pressed = false;
        t->visual_toggle_goal_hidden_pressed = false;
        t->visual_toggle_manual_pos_pressed = false;
        t->visual_delete_pressed = false;
        t->visual_copy_pressed = false;
        t->visual_select_all_pressed = false;
        tracker_clear_visual_edit_request();
        // Duplicates that never made it onto the map must not select themselves much later.
        s_visual_pending_selection.clear();
    }

    // --- Manual-Completion Sweep ---
    // Left-drag across empty map draws a rectangle and applies one majority vote to every manual
    // checkbox whose centre it covers: sweep mostly-unchecked boxes and they all get checked, sweep
    // mostly-checked ones and they all get unchecked. Same rule the template editor's Bulk Actions
    // use for hiding, so the gesture reads the same way in both places. A tie unchecks, matching the
    // editor's `count * 2 < total` test exactly.
    // The "Selection Rectangle" toggle in the View menu turns the whole gesture off.
    if (!t->is_visual_layout_editing && t->sweep_enabled) {
        ImDrawList *sweep_draw_list = ImGui::GetWindowDrawList();
        ImVec2 mouse_pos = ImGui::GetMousePos();

        if (!s_sweep_rect_active && ImGui::IsWindowHovered(ImGuiHoveredFlags_None) &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !t->map_interactions_blocked) {
            // A press that lands on a checkbox belongs to that checkbox, and one that lands on a real
            // ImGui widget (the list scrollbars, counter buttons) belongs to the widget. Only a press
            // on bare map starts a sweep.
            bool press_on_target = false;
            for (const SweepTarget &target: s_sweep_targets) {
                if (mouse_pos.x >= target.rect_min.x && mouse_pos.x <= target.rect_max.x &&
                    mouse_pos.y >= target.rect_min.y && mouse_pos.y <= target.rect_max.y) {
                    press_on_target = true;
                    break;
                }
            }
            if (!press_on_target && !ImGui::IsAnyItemHovered() && !t->is_hovering_scrollable_list) {
                s_sweep_rect_active = true;
                s_sweep_rect_start = mouse_pos;
                s_sweep_rect_armed = false;
            }
        }

        if (s_sweep_rect_active) {
            ImVec2 rect_min = ImVec2(fminf(s_sweep_rect_start.x, mouse_pos.x),
                                     fminf(s_sweep_rect_start.y, mouse_pos.y));
            ImVec2 rect_max = ImVec2(fmaxf(s_sweep_rect_start.x, mouse_pos.x),
                                     fmaxf(s_sweep_rect_start.y, mouse_pos.y));
            // A plain click is not a sweep. Below the threshold nothing is drawn and nothing is
            // applied, so clicking bare map stays the no-op it has always been.
            const float sweep_min_drag = 4.0f;
            if ((rect_max.x - rect_min.x >= sweep_min_drag) || (rect_max.y - rect_min.y >= sweep_min_drag)) {
                s_sweep_rect_armed = true;
            }

            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (s_sweep_rect_armed) {
                    // Count the vote live so the outline can already show which way the release will
                    // go, and highlight exactly the boxes that are going to change.
                    int covered = 0;
                    int on_count = 0;
                    for (const SweepTarget &target: s_sweep_targets) {
                        ImVec2 center = ImVec2((target.rect_min.x + target.rect_max.x) * 0.5f,
                                               (target.rect_min.y + target.rect_max.y) * 0.5f);
                        if (center.x < rect_min.x || center.x > rect_max.x ||
                            center.y < rect_min.y || center.y > rect_max.y)
                            continue;
                        covered++;
                        if (target.is_on) on_count++;
                    }
                    bool want_on = (on_count * 2 < covered);

                    // With nothing covered there is no vote to show, so the rectangle stays neutral
                    // in the tracker's text color instead of claiming a check or an uncheck.
                    ImU32 sweep_fill;
                    ImU32 sweep_line;
                    if (covered == 0) {
                        sweep_fill = IM_COL32(settings->text_color.r, settings->text_color.g,
                                              settings->text_color.b, 40);
                        sweep_line = IM_COL32(settings->text_color.r, settings->text_color.g,
                                              settings->text_color.b, 150);
                    } else {
                        sweep_fill = want_on
                                         ? IM_COL32(120, 220, 120, 40)
                                         : IM_COL32(220, 120, 120, 40);
                        sweep_line = want_on
                                         ? IM_COL32(120, 220, 120, 170)
                                         : IM_COL32(220, 120, 120, 170);
                    }
                    sweep_draw_list->AddRectFilled(rect_min, rect_max, sweep_fill);
                    sweep_draw_list->AddRect(rect_min, rect_max, sweep_line, 0.0f, 0, 1.5f);

                    for (const SweepTarget &target: s_sweep_targets) {
                        ImVec2 center = ImVec2((target.rect_min.x + target.rect_max.x) * 0.5f,
                                               (target.rect_min.y + target.rect_max.y) * 0.5f);
                        if (center.x < rect_min.x || center.x > rect_max.x ||
                            center.y < rect_min.y || center.y > rect_max.y)
                            continue;
                        if (target.is_on == want_on) continue; // Already there, nothing will happen to it
                        sweep_draw_list->AddRect(target.rect_min, target.rect_max, sweep_line, 0.0f, 0, 2.0f);
                    }
                }
            } else {
                // Released: apply the vote once, then persist once for the whole sweep.
                if (s_sweep_rect_armed) {
                    std::vector<const SweepTarget *> covered;
                    int on_count = 0;
                    for (const SweepTarget &target: s_sweep_targets) {
                        ImVec2 center = ImVec2((target.rect_min.x + target.rect_max.x) * 0.5f,
                                               (target.rect_min.y + target.rect_max.y) * 0.5f);
                        if (center.x < rect_min.x || center.x > rect_max.x ||
                            center.y < rect_min.y || center.y > rect_max.y)
                            continue;
                        covered.push_back(&target);
                        if (target.is_on) on_count++;
                    }

                    bool want_on = (on_count * 2 < (int) covered.size());
                    bool local_changed = false;
                    for (const SweepTarget *target: covered) {
                        if (target->is_on == want_on) continue;
                        if (sweep_apply_target(t, settings, *target, want_on)) local_changed = true;
                    }

                    // One write and one broadcast for the whole sweep, instead of the per-click
                    // path's one of each per goal.
                    if (local_changed) {
                        SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
                        settings_save(settings, t->template_data, SAVE_CONTEXT_ALL);
                        SDL_SetAtomicInt(&g_coop_broadcast_needed, 1);
                        SDL_SetAtomicInt(&g_game_data_changed, 1);
                    }
                }
                s_sweep_rect_active = false;
                s_sweep_rect_armed = false;
            }
        }
    } else {
        s_sweep_rect_active = false;
        s_sweep_rect_armed = false;
    }

    // --- Cursor Reveal Ring ---
    // When a reveal mode is active, draw a faint ring at the cursor showing the reveal radius.
    // It only appears while the mouse is moving over the tracker and fades out shortly after.
    {
        static float s_reveal_ring_alpha = 0.0f;
        ImGuiIO &io = ImGui::GetIO();
        bool reveal_active = (settings->checkbox_reveal_enabled || settings->text_reveal_enabled) &&
                             !t->is_visual_layout_editing;
        bool mouse_moving = (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f);
        if (reveal_active && mouse_moving && ImGui::IsWindowHovered(ImGuiHoveredFlags_None)) {
            s_reveal_ring_alpha = 1.0f;
        } else {
            s_reveal_ring_alpha -= io.DeltaTime * 4.0f; // ~0.25s fade-out after the mouse stops
            if (s_reveal_ring_alpha < 0.0f) s_reveal_ring_alpha = 0.0f;
        }
        if (reveal_active && s_reveal_ring_alpha > 0.0f) {
            ImU32 ring_color = IM_COL32(settings->text_color.r, settings->text_color.g, settings->text_color.b,
                                        (int) (s_reveal_ring_alpha * 90.0f));
            ImGui::GetForegroundDrawList()->AddCircle(io.MousePos, reveal_radius_screen_px(settings, t), ring_color, 64,
                                                      1.5f);
        }
    }

    // --- Info Bar ---

    // Set the background color to match the tracker, with slight opacity.
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4((float) settings->tracker_bg_color.r / 255.f,
                                                    (float) settings->tracker_bg_color.g / 255.f,
                                                    (float) settings->tracker_bg_color.b / 255.f,
                                                    230.0f / 255.f));

    // Determine the color for the WINDOW TITLE BAR text using the luminance check.
    ImVec4 title_text_color = ImVec4((float) settings->text_color.r / 255.f,
                                     (float) settings->text_color.g / 255.f,
                                     (float) settings->text_color.b / 255.f,
                                     (float) settings->text_color.a / 255.f);
    float luminance = (0.299f * settings->text_color.r + 0.587f * settings->text_color.g + 0.114f * settings->text_color
                       .b);
    if (luminance < 50) {
        // If the color is very dark, override with white for the title.
        title_text_color = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
    }
    ImGui::PushStyleColor(ImGuiCol_Text, title_text_color);

    // Enforce minimum width for the title bar. The pipe between hint chunks is
    // user-configurable (overlay_progress_separator) so fonts that lack it can
    // be replaced.
    const char *title_sep_char = (settings->overlay_progress_separator[0] != '\0')
                                     ? settings->overlay_progress_separator
                                     : "|";
    char info_window_title[256];
    snprintf(info_window_title, sizeof(info_window_title),
             "Info %s ESC: Settings %s Pan: RMB/MMB Drag %s Zoom/Scroll: Wheel %s Click: LMB %s Move Win: LMB Drag",
             title_sep_char, title_sep_char, title_sep_char, title_sep_char, title_sep_char);
    ImVec2 title_size = ImGui::CalcTextSize(info_window_title);
    // Add padding (WindowPadding * 2 + extra for safety/frame borders)
    float min_info_width = title_size.x + (ImGui::GetStyle().WindowPadding.x * 2.0f) + 40.0f;

    // Constraint: Minimum width = title width, Maximum width = unlimited
    ImGui::SetNextWindowSizeConstraints(ImVec2(min_info_width, 0.0f), ImVec2(FLT_MAX, FLT_MAX));

    // This Begin() call draws the window frame and title bar using the styles we just pushed.
    ImGui::Begin(info_window_title, nullptr,
                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing);

    t->tracker_view_focused |= ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

    // Set Font Scale for Info Bar CONTENT
    float scale_factor_info = 1.0f; // Declare local scale factor
    if (t->tracker_font && t->tracker_font->LegacySize > 0.0f) {
        scale_factor_info = settings->tracker_ui_font_size / t->tracker_font->LegacySize;
    }
    ImGui::SetWindowFontScale(scale_factor_info); // Apply scale HERE, after Begin

    // Now that the title bar is drawn, we pop its text color and push the user's
    // original text color to use for the content inside the window.
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4((float) settings->text_color.r / 255.f,
                                                (float) settings->text_color.g / 255.f,
                                                (float) settings->text_color.b / 255.f,
                                                (float) settings->text_color.a / 255.f));

    ImGui::Separator();
    ImGui::Spacing();
    ImGui::Spacing();
    ImGui::Spacing();

    char info_buffer[512];
    char formatted_time[64];

    // User-configurable segment separator (defaults to "|"). Tracker info bar
    // pads it with two spaces on each side; matches the original "  |  " visual.
    const char *info_sep_char = (settings->overlay_progress_separator[0] != '\0')
                                    ? settings->overlay_progress_separator
                                    : "|";
    char info_sep[24];
    snprintf(info_sep, sizeof(info_sep), "  %s  ", info_sep_char);

    // Use the latched completion flag (honors the optional completion thresholds).
    bool is_run_complete = t->template_data->run_completed;

    // Use frozen IGT for the info window when the run is completed, unless the timer is
    // configured to keep counting up like the window title does.
    long long display_ticks = (is_run_complete && settings->igt_freeze_on_completion)
                                  ? t->template_data->frozen_play_time_ticks
                                  : t->template_data->play_time_ticks;
    format_igt(display_ticks, t->template_data->speedrunigt_ms, formatted_time, sizeof(formatted_time),
               settings->igt_unit_spacing, settings->igt_always_show_ms);

    if (is_run_complete) {
        snprintf(info_buffer, sizeof(info_buffer),
                 "*** RUN COMPLETED! ***%sFinal Time: %s",
                 info_sep, formatted_time);
    } else {
        // This is the original info string for when the run is in progress.
        char formatted_update_time[64];
        float last_update_time_5_seconds = floorf(t->time_since_last_update / 5.0f) * 5.0f;
        format_time_since_update(last_update_time_5_seconds, formatted_update_time, sizeof(formatted_update_time),
                                 settings->igt_unit_spacing);

        char temp_chunk[512];
        const char *counter_label = "";
        int counter_done = 0, counter_total = 0;
        bool show_adv_counter = tracker_get_progress_counter(t->template_data, version, &counter_label,
                                                             &counter_done, &counter_total);
        bool show_prog_percent = tracker_progress_percent_shown(t->template_data);

        // For receivers, show co-op sync label instead of world name
        const char *info_world = t->world_name;
        char info_sync_buf[MAX_PATH_LENGTH];
        if (tracker_build_coop_sync_label(t, settings, info_sync_buf, sizeof(info_sync_buf))) {
            info_world = info_sync_buf;
        }

        // Start with the world name and run details
        if (settings->category_display_name[0] != '\0') {
            snprintf(info_buffer, sizeof(info_buffer), "%s%s%s - %s",
                     info_world,
                     info_sep,
                     settings->display_version_str,
                     settings->category_display_name);
        } else {
            snprintf(info_buffer, sizeof(info_buffer), "%s%s%s",
                     info_world,
                     info_sep,
                     settings->display_version_str);
        }

        // Conditionally add the progress part
        if (show_adv_counter && show_prog_percent) {
            snprintf(temp_chunk, sizeof(temp_chunk), "%s%s: %d/%d  -  %s: %.2f%%",
                     info_sep, counter_label, counter_done, counter_total,
                     tracker_progress_percent_label(t->template_data, "Prog"),
                     t->template_data->overall_progress_percentage);
            strncat(info_buffer, temp_chunk, sizeof(info_buffer) - strlen(info_buffer) - 1);
        } else if (show_adv_counter) {
            snprintf(temp_chunk, sizeof(temp_chunk), "%s%s: %d/%d",
                     info_sep, counter_label, counter_done, counter_total);
            strncat(info_buffer, temp_chunk, sizeof(info_buffer) - strlen(info_buffer) - 1);
        } else if (show_prog_percent) {
            snprintf(temp_chunk, sizeof(temp_chunk), "%s%s: %.2f%%",
                     info_sep, tracker_progress_percent_label(t->template_data, "Prog"),
                     t->template_data->overall_progress_percentage);
            strncat(info_buffer, temp_chunk, sizeof(info_buffer) - strlen(info_buffer) - 1);
        }

        // Add the IGT and Update Timer
        snprintf(temp_chunk, sizeof(temp_chunk), "%s%s IGT%s%s %s",
                 info_sep, formatted_time,
                 info_sep,
                 settings_hermes_enabled(settings) ? "Synced:" : "Upd:",
                 formatted_update_time);
        strncat(info_buffer, temp_chunk, sizeof(info_buffer) - strlen(info_buffer) - 1);
    }

    // This text will now be drawn using the user's selected color.
    ImGui::TextUnformatted(info_buffer);

    // Add a tooltip to the info window to explain the progress metrics.
    if (ImGui::IsWindowHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 40.0f);

        ImGui::TextUnformatted("Progress Text");

        ImGui::BulletText("World: Shows the current world name, or 'Syncing with <Host>' / 'Syncing for <Player>'\n"
            "depending on the player dropdown selection when in receiver mode.");
        ImGui::BulletText("Run Details: Shows the Display Version & Display Category.");
        ImGui::BulletText("Progress: Shows the main adv/ach counter and overall percentage.");
        ImGui::BulletText("IGT: Displays the in-game time from the stats file (ticks).");
        ImGui::BulletText("Update Timer: Shows the time since the last game file update.");

        ImGui::Separator();
        ImGui::Spacing();

        ImGui::TextUnformatted("Progress Breakdown");

        if (version <= MC_VERSION_1_11_2) {
            // Achievements
            ImGui::BulletText(
                "The Achievements counter tracks only the main goals defined in the \"advancements\" section of your template file.");
        } else {
            ImGui::BulletText(
                "The Advancements counter tracks only the main goals defined in the \"advancements\" section of your template file.");
        }

        ImGui::BulletText(
            "The Progress %% shows your total completion across all individual sub-tasks from all categories.\n"
            "Each of the following tasks has an equal weight in the calculation:");
        ImGui::Indent();
        ImGui::BulletText("Counter Goals");
        if (version > MC_VERSION_1_6_4 && version <= MC_VERSION_1_11_2) {
            // Achievement Criteria
            ImGui::BulletText("Achievement Criteria");
        } else {
            // Advancement Criteria
            ImGui::BulletText("Advancement Criteria");
            ImGui::BulletText("Recipes");
        }

        if (version == MC_VERSION_25W14CRAFTMINE) {
            ImGui::BulletText("Unlocks");
        }

        ImGui::BulletText("Individual Sub-Stats");
        ImGui::BulletText("Custom Goals");
        ImGui::BulletText("Multi-Stage Goal Stages");
        ImGui::Unindent();

        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

    ImGui::End();

    // Pop the two style colors still on the stack (WindowBg and the content's Text color).
    ImGui::PopStyleColor(2);

    // Reset Font Scale after Info Bar
    ImGui::SetWindowFontScale(1.0f);

    // Layout Control Buttons

    // --- Apply Font Scale for Control Bar Calculations AND Rendering ---
    float scale_factor_controls = 1.0f;
    if (t->tracker_font && t->tracker_font->LegacySize > 0.0f) {
        scale_factor_controls = settings->tracker_ui_font_size / t->tracker_font->LegacySize;
    }
    ImGui::SetWindowFontScale(scale_factor_controls); // Apply scale FIRST

    // --- Calculate control sizes AFTER setting the scale, using ImGui styles ---
    ImGuiStyle &style = ImGui::GetStyle();
    const float button_padding_x = style.ItemSpacing.x; // Use ImGui's item spacing
    const float frame_padding_x = style.FramePadding.x;
    // const float frame_padding_y = style.FramePadding.y;
    const float frame_height = ImGui::GetFrameHeight(); // Scaled height for buttons/checkboxes

    const float clear_button_width = frame_height; // Square button
    const float search_box_width = 250.0f; // Keep this fixed for now

    // Zoom, Reset Camera, the two locks, Manual Layout and Goal Visibility all live in the "View"
    // menu, so the bar only has to reserve that one button next to the search box. Notes stays a
    // checkbox of its own, since it opens a window rather than changing the map.
    const char *view_menu_button_label = "View";
    ImVec2 view_menu_text_size = ImGui::CalcTextSize(view_menu_button_label);
    float view_menu_button_width = view_menu_text_size.x + frame_padding_x * 2.0f;

    const char *settings_button_label = "Settings";
    ImVec2 settings_button_text_size = ImGui::CalcTextSize(settings_button_label);
    float settings_button_width = settings_button_text_size.x + frame_padding_x * 2.0f;

    // Checkbox width: the square (roughly frame_height) + inner spacing + label + padding.
    ImVec2 notes_text_size = ImGui::CalcTextSize("Notes");
    float notes_checkbox_width = frame_height + style.ItemInnerSpacing.x + notes_text_size.x + frame_padding_x * 0.5f;

    // Player dropdown is conditionally rendered between search box and the View menu
    // when a co-op lobby is active. Reserve its width (must match the SetNextItemWidth
    // used below) so subsequent controls don't get shoved off-screen.
    const float player_dropdown_width = 160.0f;
    CoopNetState controls_coop_state = g_coop_ctx ? coop_net_get_state(g_coop_ctx) : COOP_NET_IDLE;
    const bool controls_show_dropdown =
            (controls_coop_state == COOP_NET_LISTENING || controls_coop_state == COOP_NET_CONNECTED) &&
            settings->coop_player_count > 0;
    // Visibility dropdown (goal hiding mode + invert flag, 6 entries). Same combo
    // style as the coop player dropdown; width measured from the longest label so
    // no entry gets clipped by the dropdown arrow. Keep this list in sync with the
    // visibility_options labels used to render the combo below.
    static const char *const visibility_labels[] = {
        "Hide All Completed",
        "Hide All Incomplete (Inv.)",
        "Hide Template-Hidden Only",
        "Hide Template-Hidden (Inv.)",
        "Show All",
        "Show All (Inv.)",
        "Show Only Incomplete",
        "Show Only Completed",
    };
    float visibility_dropdown_width = 0.0f;
    for (const char *label: visibility_labels) {
        float w = ImGui::CalcTextSize(label).x;
        if (w > visibility_dropdown_width) visibility_dropdown_width = w;
    }
    // Room for frame padding on both sides plus the dropdown arrow button.
    // The View menu's Zoom slider takes the same width, so the two line up in the menu.
    visibility_dropdown_width += style.FramePadding.x * 2.0f + ImGui::GetFrameHeight();

    // Calculate total width using ImGui's ItemSpacing
    float controls_total_width = clear_button_width + button_padding_x +
                                 search_box_width + button_padding_x +
                                 view_menu_button_width + button_padding_x +
                                 settings_button_width + button_padding_x +
                                 notes_checkbox_width;
    if (controls_show_dropdown) {
        controls_total_width += player_dropdown_width + button_padding_x;
    }

    // Calculate button height consistently
    float control_height = frame_height; // All controls should share the same height

    // --- Position the Controls window ---
    ImVec2 controls_window_pos = ImVec2(io.DisplaySize.x - controls_total_width - style.WindowPadding.x,
                                        // Use window padding for edge spacing
                                        io.DisplaySize.y - control_height - style.WindowPadding.y);
    ImVec2 controls_window_size = ImVec2(controls_total_width, control_height);

    ImGui::SetNextWindowPos(controls_window_pos);
    ImGui::SetNextWindowSize(controls_window_size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0)); // No internal padding needed for this wrapper

    ImGui::Begin("Controls", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar();

    t->tracker_view_focused |= ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

    ImGui::SetWindowFontScale(scale_factor_controls);

    // Style for transparent buttons and checkbox
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4((float) settings->text_color.r / 255.f,
                                                (float) settings->text_color.g / 255.f,
                                                (float) settings->text_color.b / 255.f,
                                                (float) settings->text_color.a / 255.f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4((float) settings->text_color.r / 255.f,
                                                  (float) settings->text_color.g / 255.f,
                                                  (float) settings->text_color.b / 255.f,
                                                  (float) settings->text_color.a / 255.f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, (float) ADVANCELY_FADED_ALPHA / 255.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.2f, 0.2f, 0.2f, (float) ADVANCELY_FADED_ALPHA / 255.0f));
    ImGui::PushStyleColor(ImGuiCol_CheckMark, ImVec4((float) settings->text_color.r / 255.f,
                                                     (float) settings->text_color.g / 255.f,
                                                     (float) settings->text_color.b / 255.f, 1.0f));

    // We use the tracker's main text color but with the faded alpha value.
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4((float) settings->text_color.r / 255.f,
                                                        (float) settings->text_color.g / 255.f,
                                                        (float) settings->text_color.b / 255.f,
                                                        (float) ADVANCELY_FADED_ALPHA / 255.0f)); //

    // A control chosen in the settings search flashes. Bar controls also raise the bar, since the
    // settings window may cover it, and anything in the View menu opens that menu further down.
    const TrackerControl search_jump = settings_search_take_tracker_jump();
    const bool jump_opens_view_menu = search_jump != TRACKER_CONTROL_NONE && search_jump != TRACKER_CONTROL_SEARCH &&
                                      search_jump != TRACKER_CONTROL_SETTINGS && search_jump != TRACKER_CONTROL_NOTES;
    if (search_jump != TRACKER_CONTROL_NONE) ImGui::SetWindowFocus();
    if (search_jump == TRACKER_CONTROL_SEARCH) t->focus_search_box_requested = true;

    // Render the "X" button OR an invisible dummy widget to hold the space
    if (t->search_buffer[0] != '\0') {
        if (ImGui::Button("X##ClearSearch", ImVec2(clear_button_width, 0))) {
            t->search_buffer[0] = '\0'; // Clear the buffer
            t->focus_search_box_requested = true; // Re-focus the search box after clearing
        }
        if (ImGui::IsItemHovered()) {
            char clear_search_tooltip_buffer[1024];
            snprintf(clear_search_tooltip_buffer, sizeof(clear_search_tooltip_buffer),
                     "Clear Search");
            ImGui::SetTooltip("%s", clear_search_tooltip_buffer);
        }
    } else {
        // Render an invisible widget of the same size to hold the space
        ImGui::Dummy(ImVec2(clear_button_width, 0));
    }

    ImGui::SameLine();

    // Render the search box
    // Apply styles for placeholder and border
    bool search_is_active = (t->search_buffer[0] != '\0');
    if (search_is_active) {
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4((float) settings->text_color.r / 255.f,
                                                      (float) settings->text_color.g / 255.f,
                                                      (float) settings->text_color.b / 255.f, 0.8f));
    }

    // Ctrl + F or Cmd + F to focus the search box
    if (t->focus_search_box_requested) {
        ImGui::SetKeyboardFocusHere();
        t->focus_search_box_requested = false; // Reset the flag immediately after use
    }

    // Search box
    ImGui::SetNextItemWidth(search_box_width);
    ImGui::InputTextWithHint("##SearchBox", "Search...", t->search_buffer, sizeof(t->search_buffer));

    // Pop color
    ImGui::PopStyleColor(1);
    if (search_is_active) ImGui::PopStyleColor(); // Pop border color

    settings_search_flash_tracker_control(TRACKER_CONTROL_SEARCH);
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 50.0f); // Helps the text wrap nicely

        ImGui::TextUnformatted(
            "Search for goals by name, root name, icon path, or description (case-insensitive).\n"
            "Criteria also match against their Group ID, so typing a group name surfaces every\n"
            "criterion that shares that group under its parent advancement.\n"
            "A multi-stage goal matches its own description and that of the stage it is on.\n"
            "You can also use Ctrl + F (or Cmd + F on macOS).\n"
            "Using the search filter also dynamically updates the completion counters in the section headers.");
        ImGui::Separator();
        ImGui::TextUnformatted("Indicator keywords (match the colored tags in the template editor):");
        ImGui::BulletText("recipe / rcp  - recipe advancements");
        if (version >= MC_VERSION_1_7_2)
            ImGui::BulletText("complex / cmplx - %s with criteria",
                              version <= MC_VERSION_1_11_2 ? "achievements" : "advancements");
        ImGui::BulletText("hidden        - goals flagged as Hidden");
        ImGui::BulletText("row1 / r1     - criteria & sub-stats that reach the 1st overlay row");
        ImGui::BulletText("row2 / r2     - every goal on the 2nd overlay row (default or forced)");
        ImGui::BulletText("row3 / r3     - every goal on the 3rd overlay row (default or forced)");
        ImGui::BulletText("multi         - multi-stat categories (with sub-stats)");
        ImGui::BulletText("nor1          - multi-stats with sub-stats hidden from Row 1");
        ImGui::BulletText("post          - post-run statistics");
        ImGui::BulletText("calc          - calculated stats & sub-stats (value from a formula)");
        ImGui::BulletText("pos / manual  - goals with custom manual-layout coordinates");
        ImGui::BulletText("desc          - goals with a description (hover them to read it)");
        ImGui::TextUnformatted("Row keywords match the overlay row a goal actually lands on, and show the\n"
            "goal itself only (an advancement matching \"r2\" is shown without its criteria).\n"
            "Descriptions and \"desc\" work the same way, showing the goal without its criteria.\n"
            "\"complex\", \"multi\", \"nor1\" and \"post\" instead show each matching goal with all of its\n"
            "criteria or sub-stats.");
        ImGui::Separator();
        ImGui::TextUnformatted("It applies the filter to anything currently visible in the following way:");

        if (version <= MC_VERSION_1_6_4) {
            // Achievements, no advancement criteria
            ImGui::BulletText(
                "Achievements: Shows a category if its title matches.");
            ImGui::BulletText(
                "Statistics: Shows a category if its title or any of its sub-stats match.\n"
                "If only a sub-stat matches, only that specific one will be shown under its parent.");
        } else if (version <= MC_VERSION_1_11_2) {
            // Achievements and critiera
            ImGui::BulletText(
                "Achievements & Statistics: Shows a category if its title or any of its sub-criteria match.\n"
                "If only a sub-criterion matches, only that specific one will be shown under its parent.");
        } else {
            // Modern
            ImGui::BulletText(
                "Advancements, Recipes & Statistics: Shows a category if its title or any of its sub-criteria match.\n"
                "If only a sub-criterion matches, only that specific one will be shown under its parent.");
        }

        if (version == MC_VERSION_25W14CRAFTMINE) {
            // Unlocks
            ImGui::BulletText("Unlocks & Custom Goals: Shows the goal if its name matches the search term.");
        } else {
            ImGui::BulletText("Custom Goals: Shows the goal if its name matches the search term.");
        }

        ImGui::BulletText(
            "Multi-Stage Goals: Shows the goal if its main title, root name, icon path, or the text,\n"
            "stage ID, or icon path of its currently active stage matches the search term.");

        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

    // Player dropdown — only visible in coop
    {
        CoopNetState player_dd_state = g_coop_ctx ? coop_net_get_state(g_coop_ctx) : COOP_NET_IDLE;
        bool in_coop = (player_dd_state == COOP_NET_LISTENING || player_dd_state == COOP_NET_CONNECTED);

        // Snapshot the ghost roster (host-side, disconnected / not-in-lobby players)
        // so they can be listed and selected alongside the live roster.
        CoopGhostPlayer dd_ghosts[COOP_MAX_LOBBY];
        int dd_ghost_count = 0;
        if (g_coop_ctx) {
            SDL_LockMutex(g_coop_ctx->lobby_mutex);
            dd_ghost_count = g_coop_ctx->ghost_player_count;
            if (dd_ghost_count > COOP_MAX_LOBBY) dd_ghost_count = COOP_MAX_LOBBY;
            for (int gi = 0; gi < dd_ghost_count; gi++) dd_ghosts[gi] = g_coop_ctx->ghost_players[gi];
            SDL_UnlockMutex(g_coop_ctx->lobby_mutex);
        }

        if (in_coop && (settings->coop_player_count > 0 || dd_ghost_count > 0)) {
            ImGui::SameLine();

            // Build preview label
            const char *preview = "All Players";
            if (t->selected_coop_ghost_idx >= 0 && t->selected_coop_ghost_idx < dd_ghost_count) {
                const CoopGhostPlayer *selg = &dd_ghosts[t->selected_coop_ghost_idx];
                preview = selg->display_name[0] != '\0' ? selg->display_name : selg->username;
            } else if (t->selected_coop_player_idx >= 0 && t->selected_coop_player_idx < settings->coop_player_count) {
                const CoopPlayer *sel = &settings->coop_players[t->selected_coop_player_idx];
                preview = sel->display_name[0] != '\0' ? sel->display_name : sel->username;
            }

            ImGui::SetNextItemWidth(160.0f);
            const bool player_view_open = ImGui::BeginCombo("##PlayerView", preview, ImGuiComboFlags_None);
            if (!player_view_open) {
                const int player_count = settings->coop_player_count;
                int view_idx = 0;
                if (t->selected_coop_ghost_idx >= 0 && t->selected_coop_ghost_idx < dd_ghost_count)
                    view_idx = 1 + player_count + t->selected_coop_ghost_idx;
                else if (t->selected_coop_player_idx >= 0 && t->selected_coop_player_idx < player_count)
                    view_idx = 1 + t->selected_coop_player_idx;
                if (combo_wheel_step(&view_idx, 1 + player_count + dd_ghost_count)) {
                    t->selected_coop_player_idx = -1;
                    t->selected_coop_ghost_idx = -1;
                    if (view_idx > player_count) {
                        const CoopGhostPlayer *g = &dd_ghosts[view_idx - 1 - player_count];
                        t->selected_coop_ghost_idx = view_idx - 1 - player_count;
                        strncpy(t->selected_coop_ghost_uuid, g->uuid, sizeof(t->selected_coop_ghost_uuid) - 1);
                        t->selected_coop_ghost_uuid[sizeof(t->selected_coop_ghost_uuid) - 1] = '\0';
                    } else if (view_idx > 0) {
                        t->selected_coop_player_idx = view_idx - 1;
                    }
                    t->coop_view_dirty = 1;
                }
            }
            if (player_view_open) {
                // Fetch the live lobby so each entry can carry the correct
                // account_type (offline players resolve to the Notch face).
                CoopLobbyPlayer dd_lobby[COOP_MAX_LOBBY];
                int dd_lobby_count = coop_net_get_lobby_players(g_coop_ctx, dd_lobby, COOP_MAX_LOBBY);

                // "All Players" entry
                bool is_all = (t->selected_coop_player_idx == -1 && t->selected_coop_ghost_idx == -1);
                ImGui::Dummy(ImVec2(16, 16));
                ImGui::SameLine();
                if (ImGui::Selectable("All Players", is_all)) {
                    if (!is_all) {
                        t->selected_coop_player_idx = -1;
                        t->selected_coop_ghost_idx = -1;
                        // Apply the cached snapshot on the next frame instead of
                        // triggering a full disk reload — remote players may not
                        // have saved their files for several minutes.
                        t->coop_view_dirty = 1;
                    }
                }
                if (is_all) ImGui::SetItemDefaultFocus();

                // Individual players
                for (int pi = 0; pi < settings->coop_player_count; pi++) {
                    const CoopPlayer *p = &settings->coop_players[pi];
                    const char *label = p->display_name[0] != '\0' ? p->display_name : p->username;

                    AccountType acc_type = ACCOUNT_ONLINE;
                    for (int li = 0; li < dd_lobby_count; li++) {
                        if (strcmp(dd_lobby[li].uuid, p->uuid) == 0) {
                            acc_type = dd_lobby[li].is_offline ? ACCOUNT_OFFLINE : ACCOUNT_ONLINE;
                            break;
                        }
                    }
                    SDL_Texture *face = skin_cache_get_face(p->uuid, acc_type);
                    if (face) {
                        ImGui::Image((ImTextureID) face, ImVec2(16, 16));
                    } else {
                        ImGui::Dummy(ImVec2(16, 16));
                    }
                    ImGui::SameLine();

                    char player_label[128];
                    snprintf(player_label, sizeof(player_label), "%s##player_%d", label, pi);
                    bool is_selected = (t->selected_coop_player_idx == pi);
                    if (ImGui::Selectable(player_label, is_selected)) {
                        if (!is_selected) {
                            t->selected_coop_player_idx = pi;
                            t->selected_coop_ghost_idx = -1;
                            t->coop_view_dirty = 1;
                        }
                    }
                    if (is_selected) ImGui::SetItemDefaultFocus();
                }

                // Ghost players (disconnected / not currently in the lobby). Listed
                // after a faint separator so it's clear these aren't live members
                // but are still contributing to the combined progress.
                if (dd_ghost_count > 0) {
                    ImGui::Separator();
                    ImGui::TextDisabled("Not in lobby");
                    for (int gi = 0; gi < dd_ghost_count; gi++) {
                        const CoopGhostPlayer *g = &dd_ghosts[gi];
                        const char *label = g->display_name[0] != '\0' ? g->display_name : g->username;

                        AccountType acc_type = g->is_offline ? ACCOUNT_OFFLINE : ACCOUNT_ONLINE;
                        SDL_Texture *face = skin_cache_get_face(g->uuid, acc_type);
                        if (face) {
                            ImGui::Image((ImTextureID) face, ImVec2(16, 16));
                        } else {
                            ImGui::Dummy(ImVec2(16, 16));
                        }
                        ImGui::SameLine();

                        char ghost_label[128];
                        snprintf(ghost_label, sizeof(ghost_label), "%s##ghost_%d", label, gi);
                        bool is_selected = (t->selected_coop_ghost_idx == gi);
                        if (ImGui::Selectable(ghost_label, is_selected)) {
                            if (!is_selected) {
                                t->selected_coop_ghost_idx = gi;
                                t->selected_coop_player_idx = -1;
                                strncpy(t->selected_coop_ghost_uuid, g->uuid,
                                        sizeof(t->selected_coop_ghost_uuid) - 1);
                                t->selected_coop_ghost_uuid[sizeof(t->selected_coop_ghost_uuid) - 1] = '\0';
                                t->coop_view_dirty = 1;
                            }
                        }
                        if (is_selected) ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered()) {
                char tooltip_buf[768];
                snprintf(tooltip_buf, sizeof(tooltip_buf),
                         "View progress for a specific player or all players combined.\n"
                         "'All Players' shows the merged Co-op progress across everyone.\n"
                         "\n"
                         "Custom goals and manual stat checkboxes are per-player:\n"
                         " - 'All Players': booleans OR, counters sum (when merge mode is 'Any Player').\n"
                         " - Your own name: your own state, fully editable.\n"
                         " - Another player's name: read-only view of their state.");
                ImGui::SetTooltip("%s", tooltip_buf);
            }
        } else {
            // Reset to All Players when not in coop
            t->selected_coop_player_idx = -1;
            t->selected_coop_ghost_idx = -1;
        }

        // A previously selected ghost can vanish between frames (player reconnects
        // and gets promoted, toggle turned off, files age out). If so, fall back to
        // All Players so the view doesn't dangle on a stale index.
        if (t->selected_coop_ghost_idx >= 0 && t->selected_coop_ghost_idx >= dd_ghost_count) {
            t->selected_coop_ghost_idx = -1;
            t->coop_view_dirty = 1;
        }
    }

    // The View menu shortcuts land here rather than in the event handler, so a key press runs the
    // exact same code as clicking the checkbox. Each one pops the menu open afterwards, which is
    // the only feedback a state that lives in a menu can give.
    if (t->view_reset_camera_pressed) {
        if (!t->camera_locked) {
            tracker_reset_camera(t);
            t->view_menu_open_requested = true;
        }
        t->view_reset_camera_pressed = false;
    }
    if (t->view_lock_camera_pressed) {
        t->camera_locked = !t->camera_locked;
        t->view_menu_open_requested = true;
        t->view_lock_camera_pressed = false;
    }
    if (t->view_lock_layout_pressed) {
        t->layout_locked = !t->layout_locked;
        if (t->layout_locked) {
            // Same as clicking the checkbox: remember the width the grid wraps at right now.
            t->locked_layout_width = io.DisplaySize.x / t->zoom_level;
        }
        t->view_menu_open_requested = true;
        t->view_lock_layout_pressed = false;
    }
    if (t->view_toggle_manual_layout_pressed) {
        // The same gate the checkbox has: visual layout editing forces Manual Layout on, and
        // without a template there is nothing to lay out.
        if (t->template_data && !t->is_visual_layout_editing) {
            settings->use_manual_layout = !settings->use_manual_layout;
            settings_save(settings, t->template_data, SAVE_CONTEXT_ALL);
            t->view_menu_open_requested = true;
        }
        t->view_toggle_manual_layout_pressed = false;
    }
    if (t->view_toggle_sweep_pressed) {
        // Same gate as the checkbox: the Visual Layout Editor has a selection rectangle of its own.
        if (!t->is_visual_layout_editing) {
            t->sweep_enabled = !t->sweep_enabled;
            t->view_menu_open_requested = true;
        }
        t->view_toggle_sweep_pressed = false;
    }

    // Counts down while a shortcut-opened menu is on screen. Zero means the menu stays put, which
    // is what clicking the button gives.
    static float s_view_menu_auto_close_timer = 0.0f;

    ImGui::SameLine();

    // Everything about how the map is shown lives in this one menu, so the bar over the map stays
    // a search field and two buttons. Same popup pattern the template editor uses for its Import
    // and Bulk Actions menus.
    if (ImGui::Button(view_menu_button_label)) {
        ImGui::OpenPopup("view_menu_popup");
        s_view_menu_auto_close_timer = 0.0f; // Asked for by hand, so it stays until dismissed.
    }
    settings_search_flash_tracker_control(TRACKER_CONTROL_VIEW);
    // The menu hangs off the button rather than the mouse, so a shortcut press puts it in the same
    // place a click does no matter where the cursor happens to be. Anchored bottom-right, so it
    // grows up and to the left, away from the screen edges the control bar sits in.
    ImVec2 view_menu_anchor = ImVec2(ImGui::GetItemRectMax().x,
                                     ImGui::GetItemRectMin().y - style.ItemSpacing.y);
    if (ImGui::IsItemHovered() && !ImGui::IsPopupOpen("view_menu_popup")) {
        char control_tooltip_buffer[1280];
        tracker_control_tooltip(TRACKER_CONTROL_VIEW, settings, false, control_tooltip_buffer,
                                sizeof(control_tooltip_buffer));
        ImGui::SetTooltip("%s", control_tooltip_buffer);
    }

    // A shortcut toggled one of the states below, so show the menu holding it. Another toggle
    // while it is already up starts the countdown over.
    if (t->view_menu_open_requested) {
        ImGui::OpenPopup("view_menu_popup");
        s_view_menu_auto_close_timer = VIEW_MENU_AUTO_CLOSE_DELAY + VIEW_MENU_FADE_DURATION;
        t->view_menu_open_requested = false;
    }

    // Opened from the settings search, so by hand too.
    if (jump_opens_view_menu) {
        ImGui::OpenPopup("view_menu_popup");
        s_view_menu_auto_close_timer = 0.0f;
    }

    // Run the countdown and turn what is left of it into the window's opacity.
    if (!ImGui::IsPopupOpen("view_menu_popup")) s_view_menu_auto_close_timer = 0.0f;
    bool view_menu_expired = false;
    float view_menu_alpha = 1.0f;
    if (s_view_menu_auto_close_timer > 0.0f) {
        s_view_menu_auto_close_timer -= io.DeltaTime;
        if (s_view_menu_auto_close_timer <= 0.0f) {
            s_view_menu_auto_close_timer = 0.0f;
            view_menu_expired = true;
            // The popup is still submitted on the frame it closes, so it has to be invisible by
            // then. Leaving the alpha at its default would end the fade on one bright frame.
            view_menu_alpha = 0.0f;
        } else if (s_view_menu_auto_close_timer < VIEW_MENU_FADE_DURATION) {
            view_menu_alpha = s_view_menu_auto_close_timer / VIEW_MENU_FADE_DURATION;
        }
    }

    ImGui::SetNextWindowPos(view_menu_anchor, ImGuiCond_Always, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fmaxf(view_menu_alpha, VIEW_MENU_MIN_ALPHA));

    if (ImGui::BeginPopup("view_menu_popup")) {
        // A popup is its own ImGui window, so the control bar's font scale does not carry into it.
        ImGui::SetWindowFontScale(scale_factor_controls);

        // Reaching for the menu keeps it. The countdown only exists so a menu nobody asked to see
        // goes away on its own, and a half-faded menu under the cursor would be a trap.
        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows |
                                   ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) ||
            ImGui::IsAnyItemActive()) {
            s_view_menu_auto_close_timer = 0.0f;
            view_menu_expired = false;
        }
        if (view_menu_expired) ImGui::CloseCurrentPopup();

        // --- Zoom ---
        // The endpoints are the same limits the mouse wheel clamps to below, and the anchoring
        // matches as well: the wheel keeps the point under the cursor still, so the slider keeps
        // the center of the screen still. Ctrl + click (Cmd on macOS) types an exact value.
        float zoom_value = t->zoom_level;
        ImGui::SetNextItemWidth(visibility_dropdown_width);
        if (ImGui::SliderFloat("Zoom", &zoom_value, TRACKER_ZOOM_MIN, TRACKER_ZOOM_MAX, "%.3fx",
                               ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic)) {
            ImVec2 screen_center = ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f);
            ImVec2 center_before_zoom = ImVec2((screen_center.x - t->camera_offset.x) / t->zoom_level,
                                               (screen_center.y - t->camera_offset.y) / t->zoom_level);
            float old_zoom = t->zoom_level;
            t->zoom_level = zoom_value;
            t->camera_offset.x += center_before_zoom.x * (old_zoom - t->zoom_level);
            t->camera_offset.y += center_before_zoom.y * (old_zoom - t->zoom_level);
        }
        settings_search_flash_tracker_control(TRACKER_CONTROL_ZOOM);
        if (ImGui::IsItemHovered()) {
            char control_tooltip_buffer[1280];
            tracker_control_tooltip(TRACKER_CONTROL_ZOOM, settings, false, control_tooltip_buffer,
                                    sizeof(control_tooltip_buffer));
            ImGui::SetTooltip("%s", control_tooltip_buffer);
        }

        ImGui::Separator();

        // "Reset Camera" button, it also turns off the lock layout
        if (ImGui::Button("Reset Camera")) {
            tracker_reset_camera(t);
        }

        settings_search_flash_tracker_control(TRACKER_CONTROL_RESET_CAMERA);
        if (ImGui::IsItemHovered()) {
            char control_tooltip_buffer[1280];
            tracker_control_tooltip(TRACKER_CONTROL_RESET_CAMERA, settings, false, control_tooltip_buffer,
                                    sizeof(control_tooltip_buffer));
            ImGui::SetTooltip("%s", control_tooltip_buffer);
        }

        // "Lock Camera" checkbox
        ImGui::Checkbox("Lock Camera", &t->camera_locked);

        settings_search_flash_tracker_control(TRACKER_CONTROL_LOCK_CAMERA);
        if (ImGui::IsItemHovered()) {
            char control_tooltip_buffer[1280];
            tracker_control_tooltip(TRACKER_CONTROL_LOCK_CAMERA, settings, false, control_tooltip_buffer,
                                    sizeof(control_tooltip_buffer));
            ImGui::SetTooltip("%s", control_tooltip_buffer);
        }

        // "Lock Layout" checkbox
        if (ImGui::Checkbox("Lock Layout", &t->layout_locked)) {
            if (t->layout_locked) {
                // When locking, store the current scroll position
                t->locked_layout_width = io.DisplaySize.x / t->zoom_level; // Store the current width
            }
        }

        settings_search_flash_tracker_control(TRACKER_CONTROL_LOCK_LAYOUT);
        if (ImGui::IsItemHovered()) {
            char control_tooltip_buffer[1280];
            tracker_control_tooltip(TRACKER_CONTROL_LOCK_LAYOUT, settings, false, control_tooltip_buffer,
                                    sizeof(control_tooltip_buffer));
            ImGui::SetTooltip("%s", control_tooltip_buffer);
        }

        // "Selection Rectangle" checkbox. Sits with the two locks since, like them, it is about
        // keeping stray mouse input from changing something. Greyed out while the Visual Layout
        // Editor runs, which draws its own selection rectangle that this toggle does not touch.
        ImGui::BeginDisabled(t->is_visual_layout_editing);
        ImGui::Checkbox("Selection Rectangle", &t->sweep_enabled);
        ImGui::EndDisabled();
        settings_search_flash_tracker_control(TRACKER_CONTROL_SELECTION_RECT);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            char control_tooltip_buffer[1280];
            tracker_control_tooltip(TRACKER_CONTROL_SELECTION_RECT, settings, t->is_visual_layout_editing,
                                    control_tooltip_buffer,
                                    sizeof(control_tooltip_buffer));
            ImGui::SetTooltip("%s", control_tooltip_buffer);
        }

        ImGui::Separator();

        // Locked while the Visual Layout Editor is active: that mode forces "Manual Layout" ON,
        // so toggling it off here would break active editing.
        ImGui::BeginDisabled(!t->template_data || t->is_visual_layout_editing); // Prevent crashing if template_data is null
        bool temp_manual = settings->use_manual_layout;
        if (ImGui::Checkbox("Manual Layout", &temp_manual)) {
            settings->use_manual_layout = temp_manual;
            settings_save(settings, t->template_data, SAVE_CONTEXT_ALL); // Save the preference instantly
        }
        ImGui::EndDisabled();
        // Hover text outside the disabled scope so the tooltip still shows while the checkbox is locked.
        settings_search_flash_tracker_control(TRACKER_CONTROL_MANUAL_LAYOUT);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            char control_tooltip_buffer[1280];
            tracker_control_tooltip(TRACKER_CONTROL_MANUAL_LAYOUT, settings, t->is_visual_layout_editing,
                                    control_tooltip_buffer,
                                    sizeof(control_tooltip_buffer));
            ImGui::SetTooltip("%s", control_tooltip_buffer);
        }

        ImGui::Separator();

        // "Visibility" dropdown - quick switch for goal_hiding_mode + invert_hiding_mode.
        // Six entries cover every combination of the 3 modes and the invert flag.
        // Locked while the Visual Layout Editor is active: that mode forces "Show All" so every
        // goal stays visible while repositioning, so switching the mode here would be misleading.
        ImGui::BeginDisabled(!t->template_data || t->is_visual_layout_editing); {
            struct VisibilityOption {
                const char *label;
                GoalHidingMode mode;
                bool inverted;
            };
            static const VisibilityOption visibility_options[] = {
                {"Hide All Completed", HIDE_ALL_COMPLETED, false},
                {"Hide All Incomplete (Inv.)", HIDE_ALL_COMPLETED, true},
                {"Hide Template-Hidden Only", HIDE_ONLY_TEMPLATE_HIDDEN, false},
                {"Hide Template-Hidden (Inv.)", HIDE_ONLY_TEMPLATE_HIDDEN, true},
                {"Show All", SHOW_ALL, false},
                {"Show All (Inv.)", SHOW_ALL, true},
                {"Show Only Incomplete", SHOW_ONLY_INCOMPLETE, false},
                {"Show Only Completed", SHOW_ONLY_INCOMPLETE, true},
            };
            const int visibility_option_count = (int) (sizeof(visibility_options) / sizeof(visibility_options[0]));

            int current_idx = 0;
            for (int i = 0; i < visibility_option_count; i++) {
                if (visibility_options[i].mode == settings->goal_hiding_mode &&
                    visibility_options[i].inverted == settings->invert_hiding_mode) {
                    current_idx = i;
                    break;
                }
            }

            ImGui::SetNextItemWidth(visibility_dropdown_width);
            const bool visibility_open = ImGui::BeginCombo("##VisibilityMode", visibility_options[current_idx].label);
            if (!visibility_open && combo_wheel_step(&current_idx, visibility_option_count)) {
                settings->goal_hiding_mode = visibility_options[current_idx].mode;
                settings->invert_hiding_mode = visibility_options[current_idx].inverted;
                settings_save(settings, t->template_data, SAVE_CONTEXT_ALL);
            }
            if (visibility_open) {
                for (int i = 0; i < visibility_option_count; i++) {
                    bool is_selected = (i == current_idx);
                    if (ImGui::Selectable(visibility_options[i].label, is_selected)) {
                        if (i != current_idx) {
                            settings->goal_hiding_mode = visibility_options[i].mode;
                            settings->invert_hiding_mode = visibility_options[i].inverted;
                            settings_save(settings, t->template_data, SAVE_CONTEXT_ALL);
                        }
                    }
                    if (is_selected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            settings_search_flash_tracker_control(TRACKER_CONTROL_VISIBILITY);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                char control_tooltip_buffer[1280];
                tracker_control_tooltip(TRACKER_CONTROL_VISIBILITY, settings, t->is_visual_layout_editing,
                                        control_tooltip_buffer,
                                        sizeof(control_tooltip_buffer));
                ImGui::SetTooltip("%s", control_tooltip_buffer);
            }
        }
        ImGui::EndDisabled();

        ImGui::SetWindowFontScale(1.0f);
        ImGui::EndPopup();
    }

    ImGui::PopStyleVar(); // ImGuiStyleVar_Alpha, pushed whether or not the popup is up

    // The event handler needs to know whether this menu is on screen, so its own shortcuts can
    // still fire while it is open.
    t->view_menu_popup_open = ImGui::IsPopupOpen("view_menu_popup");

    ImGui::SameLine();

    if (ImGui::Button(settings_button_label)) {
        t->settings_button_pressed = true;
    }
    settings_search_flash_tracker_control(TRACKER_CONTROL_SETTINGS);
    if (ImGui::IsItemHovered()) {
        char control_tooltip_buffer[1280];
        tracker_control_tooltip(TRACKER_CONTROL_SETTINGS, settings, false, control_tooltip_buffer,
                                sizeof(control_tooltip_buffer));
        ImGui::SetTooltip("%s", control_tooltip_buffer);
    }

    ImGui::SameLine();

    // The "Notes" checkbox stays in the bar. The View menu is about how the map itself is drawn,
    // and the notes are a window of their own that has nothing to do with the view.
    ImGui::Checkbox("Notes", &t->notes_window_open);
    settings_search_flash_tracker_control(TRACKER_CONTROL_NOTES);
    if (ImGui::IsItemHovered()) {
        char control_tooltip_buffer[1280];
        tracker_control_tooltip(TRACKER_CONTROL_NOTES, settings, false, control_tooltip_buffer,
                                sizeof(control_tooltip_buffer));
        ImGui::SetTooltip("%s", control_tooltip_buffer);
    }

    ImGui::PopStyleColor(5); // Pop the style colors, there's 5 of them

    // Reset Font Scale after Control Bar content
    ImGui::SetWindowFontScale(1.0f); // Reset scale HERE, before End

    ImGui::End(); // End Layout Controls Window

    // Reset Font Scale after Control Bar
    ImGui::SetWindowFontScale(1.0f);


    // --- Render Notes Window ---

    t->is_notes_focused = false;
    if (t->notes_window_open) {
        // A static title with a hidden ID (##AdvancelyNotes) ensures the window's size
        // and position are always remembered by ImGui.
        const char *notes_window_title = "Notes##AdvancelyNotes";

        ImGui::SetNextWindowSize(ImVec2(400, 300), ImGuiCond_FirstUseEver);

        if (ImGui::Begin(notes_window_title, &t->notes_window_open)) {
            t->is_notes_focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
            // Display the dynamic context (world or template name) inside the window.
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1.0f)); // Dim the context text
            if (settings->per_world_notes) {
                ImGui::Text("World: %s", t->world_name[0] != '\0' ? t->world_name : "No World Loaded");
            } else {
                char formatted_category[128];
                format_category_string(settings->category, formatted_category, sizeof(formatted_category));
                char formatted_flag[128];
                format_category_string(settings->optional_flag, formatted_flag, sizeof(formatted_flag));
                ImGui::Text("Template: %s - %s%s%s",
                            settings->version_str,
                            formatted_category,
                            *settings->optional_flag ? " - " : "",
                            *settings->optional_flag ? formatted_flag : "");
            }
            ImGui::PopStyleColor();
            ImGui::Separator();

            // If the "Use Settings Font" option is enabled, push the UI font.
            bool roboto_font_pushed = false;
            if (settings->notes_use_roboto_font && t->roboto_font) {
                ImGui::PushFont(t->roboto_font);
                roboto_font_pushed = true; // 2. Set the flag to true only if we push the font.
            }

            // Calculate the editor size to leave just enough space for the checkbox at the bottom.
            float bottom_widget_height = ImGui::GetFrameHeightWithSpacing();
            ImVec2 editor_size = ImVec2(-FLT_MIN, -bottom_widget_height);

            // Draw the text editor and generate dynamic IDs for widgets
            char widget_id[64];
            snprintf(widget_id, sizeof(widget_id), "##NotesEditor%d", t->notes_widget_id_counter);

            // Per-world notes without a world have no file to go to, so anything typed would be lost.
            bool notes_without_world = settings->per_world_notes && t->notes_path[0] == '\0';

            ImGuiInputTextFlags flags = ImGuiInputTextFlags_AllowTabInput;
            if (notes_without_world) flags |= ImGuiInputTextFlags_ReadOnly;

            // ImGui reverts the InputText buffer to its focus-time content when the
            // user presses ESC, with no flag to disable it. Snapshot the buffer
            // before the call and restore it if ESC just deactivated the field.
            static char notes_pre_input_snapshot[sizeof(t->notes_buffer)];
            memcpy(notes_pre_input_snapshot, t->notes_buffer, sizeof(t->notes_buffer));

            // Saved once the call returns: only then does notes_buffer hold the edit. An edit callback
            // runs on ImGui's internal copy first, so saving from there always lagged one edit behind.
            if (ImGui::InputTextMultiline(widget_id, t->notes_buffer, sizeof(t->notes_buffer), editor_size, flags)) {
                tracker_save_notes(t, settings);
            }

            if (notes_without_world) {
                // InputTextMultiline has no hint of its own, so the hint is drawn into the empty box.
                const char *notes_hint = "Load a world to write per-world notes.";
                ImVec2 box_min = ImGui::GetItemRectMin();
                ImVec2 box_max = ImGui::GetItemRectMax();
                ImVec2 padding = ImGui::GetStyle().FramePadding;
                if (t->notes_buffer[0] == '\0') {
                    ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                                                        ImVec2(box_min.x + padding.x, box_min.y + padding.y),
                                                        ImGui::GetColorU32(ImGuiCol_TextDisabled), notes_hint,
                                                        nullptr, box_max.x - box_min.x - padding.x * 2.0f);
                }
                if (ImGui::IsItemHovered()) {
                    char notes_hint_tooltip_buffer[256];
                    snprintf(notes_hint_tooltip_buffer, sizeof(notes_hint_tooltip_buffer),
                             "Per-World Notes are saved for each world, and no world is loaded yet.\n"
                             "Load a world, or turn off Per-World Notes to write notes for the template.");
                    ImGui::SetTooltip("%s", notes_hint_tooltip_buffer);
                }
            }

            if (ImGui::IsItemDeactivated() && ImGui::IsKeyPressed(ImGuiKey_Escape, false) &&
                memcmp(notes_pre_input_snapshot, t->notes_buffer, sizeof(t->notes_buffer)) != 0) {
                memcpy(t->notes_buffer, notes_pre_input_snapshot, sizeof(t->notes_buffer));
                tracker_save_notes(t, settings);
            }


            // --- Controls at the bottom of the window ---
            // Per-World Toggle — disabled for receivers in coop (no world file available)
            bool rcv_notes_locked = (settings->network_mode == NETWORK_RECEIVER &&
                                     g_coop_ctx && coop_net_get_state(g_coop_ctx) == COOP_NET_CONNECTED);
            if (rcv_notes_locked) {
                // Force per-template for receivers and reload if it was per-world
                if (settings->per_world_notes) {
                    settings->per_world_notes = false;
                    tracker_update_notes_path(t, settings);
                    tracker_load_notes(t, settings);
                    settings_save(settings, nullptr, SAVE_CONTEXT_ALL);
                }
                ImGui::BeginDisabled();
            }
            if (ImGui::Checkbox("Per-World Notes", &settings->per_world_notes)) {
                // When toggled, immediately update the path and reload the notes
                tracker_update_notes_path(t, settings);
                tracker_load_notes(t, settings);
                settings_save(settings, nullptr, SAVE_CONTEXT_ALL); // Save the setting change
            }
            if (rcv_notes_locked)
                ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                char per_world_notes_tooltip_buffer[512];
                if (rcv_notes_locked) {
                    snprintf(per_world_notes_tooltip_buffer, sizeof(per_world_notes_tooltip_buffer),
                             "Per-World notes are not available in Co-op as a receiver.\n"
                             "Notes are saved per template while connected.");
                } else {
                    snprintf(per_world_notes_tooltip_buffer, sizeof(per_world_notes_tooltip_buffer),
                             "When enabled, notes are saved for each world individually.\n"
                             "When disabled, notes are shared for the current template.");
                }
                ImGui::SetTooltip("%s", per_world_notes_tooltip_buffer);
            }

            ImGui::SameLine();

            // Font Toggle (aligned to the right)
            const char *checkbox_label = "Use Settings/UI Font";
            float checkbox_width = ImGui::CalcTextSize(checkbox_label).x + ImGui::GetFrameHeightWithSpacing();
            ImGui::SetCursorPosX(ImGui::GetWindowWidth() - checkbox_width - ImGui::GetStyle().WindowPadding.x);
            if (ImGui::Checkbox(checkbox_label, &settings->notes_use_roboto_font)) {
                // Only the font changes, so the full template reload the settings watcher would start
                // (which reloads the notes from disk) has nothing to do.
                SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
                settings_save(settings, nullptr, SAVE_CONTEXT_ALL);
            }
            if (ImGui::IsItemHovered()) {
                char use_settings_font_tooltip_buffer[512];
                snprintf(use_settings_font_tooltip_buffer, sizeof(use_settings_font_tooltip_buffer),
                         "Toggle whether to use the settings font and -size for the notes editor (better readability).");
                ImGui::SetTooltip(
                    "%s", use_settings_font_tooltip_buffer);
            }

            // Pop the UI font only if we pushed it in this frame.
            if (roboto_font_pushed) {
                // 3. Base the pop operation on the local flag, not the setting.
                ImGui::PopFont();
            }
        }
        // End() must always be called to match a Begin(), regardless of its return value.
        ImGui::End();
    }

    // Pan and zoom logic (Moved to bottom to respect is_hovering_scrollable_list flag set during render)
    // "Lock Camera" only blocks these mouse gestures. The zoom slider and Reset Camera in the View
    // menu are deliberate actions, so they keep working while the camera is locked.
    if (!t->camera_locked && ImGui::IsWindowHovered()) {
        if (!t->is_hovering_scrollable_list && io.MouseWheel != 0) {
            ImVec2 mouse_pos_in_window = ImGui::GetMousePos();
            ImVec2 mouse_pos_before_zoom = ImVec2((mouse_pos_in_window.x - t->camera_offset.x) / t->zoom_level,
                                                  (mouse_pos_in_window.y - t->camera_offset.y) / t->zoom_level);
            float old_zoom = t->zoom_level;
            t->zoom_level += io.MouseWheel * 0.1f * t->zoom_level;
            if (t->zoom_level < TRACKER_ZOOM_MIN) t->zoom_level = TRACKER_ZOOM_MIN;
            if (t->zoom_level > TRACKER_ZOOM_MAX) t->zoom_level = TRACKER_ZOOM_MAX;
            t->camera_offset.x += (mouse_pos_before_zoom.x * (old_zoom - t->zoom_level));
            t->camera_offset.y += (mouse_pos_before_zoom.y * (old_zoom - t->zoom_level));
        }
        if (ImGui::IsMouseDragging(ImGuiMouseButton_Right) || ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
            t->camera_offset.x += io.MouseDelta.x;
            t->camera_offset.y += io.MouseDelta.y;
        }
    }

    // Edge auto-pan: dragging an element or a rectangle towards a window border scrolls the map that
    // way, and the further the mouse goes past the border the faster it scrolls. Sub-pixel world
    // movement is carried over between frames so a slow pan still moves the dragged group instead of
    // being lost to rounding. Serves both rectangles: the layout editor's selection marquee and the
    // completion sweep on the normal map, so a sweep can reach goals parked off screen.
    static float s_autopan_world_rem_x = 0.0f;
    static float s_autopan_world_rem_y = 0.0f;
    bool autopan_layout = t->is_visual_layout_editing &&
                          (t->visual_autopan_drag_pos != nullptr || t->visual_select_rect_active);
    bool autopan_sweep = !t->is_visual_layout_editing && s_sweep_rect_active;
    bool autopan_possible = !t->camera_locked && ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
                            (autopan_layout || autopan_sweep);
    if (!autopan_possible) {
        s_autopan_world_rem_x = 0.0f;
        s_autopan_world_rem_y = 0.0f;
    } else {
        const float edge_margin = 60.0f; // Border band where auto-pan starts
        const float base_speed = 600.0f; // Pixels per second one full band width past the inner edge
        const float max_speed_factor = 4.0f; // Cap on how much being far outside speeds it up

        ImVec2 win_min = ImGui::GetWindowPos();
        ImVec2 win_size = ImGui::GetWindowSize();
        ImVec2 win_max = ImVec2(win_min.x + win_size.x, win_min.y + win_size.y);
        ImVec2 mouse = ImGui::GetMousePos();
        float dt = (io.DeltaTime > 0.0f) ? io.DeltaTime : (1.0f / 60.0f);

        ImVec2 pan_delta = ImVec2(0.0f, 0.0f);
        if (mouse.x > win_max.x - edge_margin) {
            float p = fminf((mouse.x - (win_max.x - edge_margin)) / edge_margin, max_speed_factor);
            pan_delta.x -= base_speed * p * dt;
        } else if (mouse.x < win_min.x + edge_margin) {
            float p = fminf(((win_min.x + edge_margin) - mouse.x) / edge_margin, max_speed_factor);
            pan_delta.x += base_speed * p * dt;
        }
        if (mouse.y > win_max.y - edge_margin) {
            float p = fminf((mouse.y - (win_max.y - edge_margin)) / edge_margin, max_speed_factor);
            pan_delta.y -= base_speed * p * dt;
        } else if (mouse.y < win_min.y + edge_margin) {
            float p = fminf(((win_min.y + edge_margin) - mouse.y) / edge_margin, max_speed_factor);
            pan_delta.y += base_speed * p * dt;
        }

        if (pan_delta.x != 0.0f || pan_delta.y != 0.0f) {
            // The rects recorded while rendering belong to the camera as it was this frame.
            ImVec2 pre_pan_camera = t->camera_offset;
            t->camera_offset.x += pan_delta.x;
            t->camera_offset.y += pan_delta.y;

            // Keep each rectangle's origin on the world point it was started from.
            if (t->visual_select_rect_active) {
                t->visual_select_rect_start.x += pan_delta.x;
                t->visual_select_rect_start.y += pan_delta.y;
            }
            if (s_sweep_rect_active) {
                s_sweep_rect_start.x += pan_delta.x;
                s_sweep_rect_start.y += pan_delta.y;
            }

            if (t->visual_autopan_drag_pos) {
                // The dragged element moves the opposite way through the world so it stays under
                // the cursor while the camera travels.
                float world_dx = -pan_delta.x / t->zoom_level + s_autopan_world_rem_x;
                float world_dy = -pan_delta.y / t->zoom_level + s_autopan_world_rem_y;
                float dx = truncf(world_dx);
                float dy = truncf(world_dy);
                s_autopan_world_rem_x = world_dx - dx;
                s_autopan_world_rem_y = world_dy - dy;

                if (dx != 0.0f || dy != 0.0f) {
                    ManualPos *dragged = t->visual_autopan_drag_pos;
                    dragged->x = fminf(fmaxf(roundf(dragged->x + dx), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                    dragged->y = fminf(fmaxf(roundf(dragged->y + dy), -MANUAL_POS_MAX), MANUAL_POS_MAX);

                    if (s_visual_selected_items.count(dragged) > 0) {
                        for (ManualPos *sel_pos: s_visual_selected_items) {
                            if (sel_pos == dragged) continue;
                            if (!sel_pos->is_set && visual_pos_has_selected_ancestor(sel_pos)) continue;
                            init_unset_pos_from_screen(sel_pos, t->zoom_level, pre_pan_camera);
                            sel_pos->x = fminf(fmaxf(roundf(sel_pos->x + dx), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                            sel_pos->y = fminf(fmaxf(roundf(sel_pos->y + dy), -MANUAL_POS_MAX), MANUAL_POS_MAX);
                        }
                    }

                    t->visual_layout_just_dragged = true;
                    SDL_SetAtomicInt(&g_templates_changed, 1);
                }
            }
        }
    }

    // Pop the font at the very end, so everything inside TrackerMap uses it.
    if (t->tracker_font) {
        ImGui::PopFont();
    }


    ImGui::End(); // End TrackerMap window
}


// -------------------------------------------- TRACKER RENDERING END --------------------------------------------


void tracker_clear_coop_snapshot_cache(Tracker *t) {
    if (!t) return;
    for (int i = 0; i < MAX_COOP_PLAYERS; i++) {
        if (t->coop_player_snapshots[i]) {
            free(t->coop_player_snapshots[i]);
            t->coop_player_snapshots[i] = nullptr;
        }
        t->coop_player_snapshot_sizes[i] = 0;
    }
    for (int i = 0; i < COOP_MAX_LOBBY; i++) {
        if (t->coop_ghost_snapshots[i]) {
            free(t->coop_ghost_snapshots[i]);
            t->coop_ghost_snapshots[i] = nullptr;
        }
        t->coop_ghost_snapshot_sizes[i] = 0;
    }
    t->coop_ghost_snapshot_count = 0;
    if (t->coop_merged_snapshot) {
        free(t->coop_merged_snapshot);
        t->coop_merged_snapshot = nullptr;
    }
    t->coop_merged_snapshot_size = 0;
    t->coop_view_dirty = 0;
}

void tracker_reinit_template(Tracker *t, AppSettings *settings) {
    if (!t) return;

    log_message(LOG_INFO, "[TRACKER] Re-initializing template...\n");

    // Preserve any active visual-layout selection across the reallocation below: capture the selected
    // items' stable keys now (while the old pointers are still valid) so they can be re-matched to the
    // freshly parsed ManualPos objects on the next frame.
    tracker_capture_visual_selection_for_reload();

    // Invalidate coop snapshot cache: serialized buffers are tied to the OLD
    // template layout (goal counts / order). Applying them after a template
    // swap would misalign fields or drop goals.
    tracker_clear_coop_snapshot_cache(t);

    // Legacy per-player baselines are keyed to template_base in their filenames,
    // so a template change effectively orphans them. Clear in-memory state so
    // the next update re-loads / re-captures against the new template.
    tracker_clear_legacy_player_snapshots(t);

    // --- BACKUP SCROLL STATE ---
    // We use a map to store the scroll_y value keyed by the category's root_name.
    // This ensures we restore the correct scroll position to the correct category
    // even if the order changes or items are added/removed.
    std::map<std::string, float> scroll_backup;

    if (t->template_data) {
        // Backup Advancements
        if (t->template_data->advancements) {
            for (int i = 0; i < t->template_data->advancement_count; i++) {
                if (t->template_data->advancements[i] && t->template_data->advancements[i]->scroll_y > 0.0f) {
                    scroll_backup[t->template_data->advancements[i]->root_name] = t->template_data->advancements[i]->
                            scroll_y;
                }
            }
        }
        // Backup Stats
        if (t->template_data->stats) {
            for (int i = 0; i < t->template_data->stat_count; i++) {
                if (t->template_data->stats[i] && t->template_data->stats[i]->scroll_y > 0.0f) {
                    scroll_backup[t->template_data->stats[i]->root_name] = t->template_data->stats[i]->scroll_y;
                }
            }
        }
    }

    // Update the paths from settings.json
    tracker_reinit_paths(t, settings);

    // Reload background textures after paths are updated
    tracker_reload_background_textures(t, settings);

    // Free all the old advancement, stat, etc. data
    if (t->template_data) {
        tracker_free_template_data(t->template_data);

        // After clearing, ensure the snapshot name is also cleared to force a new snapshot
        t->template_data->snapshot_world_name[0] = '\0';
    }
    // Load and parse data from the new template files
    tracker_load_and_parse_data(t, settings);

    // --- RESTORE SCROLL STATE ---
    if (t->template_data && !scroll_backup.empty()) {
        // Restore Advancements
        if (t->template_data->advancements) {
            for (int i = 0; i < t->template_data->advancement_count; i++) {
                if (t->template_data->advancements[i]) {
                    auto it = scroll_backup.find(t->template_data->advancements[i]->root_name);
                    if (it != scroll_backup.end()) {
                        t->template_data->advancements[i]->scroll_y = it->second;
                    }
                }
            }
        }
        // Restore Stats
        if (t->template_data->stats) {
            for (int i = 0; i < t->template_data->stat_count; i++) {
                if (t->template_data->stats[i]) {
                    auto it = scroll_backup.find(t->template_data->stats[i]->root_name);
                    if (it != scroll_backup.end()) {
                        t->template_data->stats[i]->scroll_y = it->second;
                    }
                }
            }
        }
    }

    // Drop Compact-cycle and pop-out-stack individual-goal selections that don't exist in the new
    // template, so the settings dropdowns don't keep stale selections after a template switch
    // (manual or via editor).
    settings_prune_compact_cycle_items(settings, t->template_data);
    settings_prune_compact_stack_items(settings, t->template_data);
}

bool tracker_hermes_live_stat(const Tracker *t, const char *root_name, double *value) {
    const auto *live = t ? static_cast<const std::unordered_map<std::string, double> *>(t->hermes_live_stats) : nullptr;
    if (!live || !root_name) return false;
    auto it = live->find(root_name);
    if (it == live->end()) return false;
    *value = it->second;
    return true;
}

void tracker_refresh_hermes_log(Tracker *t, const AppSettings *settings) {
    if (!t || !settings) return;

    // When Hermes is disabled, forget the file and reset state.
    if (!settings_hermes_enabled(settings)) {
        t->hermes_log_path[0] = '\0';
        t->hermes_file_offset = 0;
        t->hermes_active = false;
        t->hermes_world_name[0] = '\0';
        return;
    }

    // No world resolved yet: nothing to attach to.
    if (t->world_name[0] == '\0' || t->saves_path[0] == '\0') return;

    // Already attached to the current world: leave the read offset untouched so the
    // live poll keeps tailing from where it left off.
    if (t->hermes_active && t->hermes_log_path[0] != '\0' &&
        strcmp(t->hermes_world_name, t->world_name) == 0) {
        return;
    }

    // World changed (or nothing detected yet): drop the old path and re-detect.
    t->hermes_log_path[0] = '\0';
    t->hermes_file_offset = 0;
    t->hermes_active = false;
    if (auto *live = static_cast<std::unordered_map<std::string, double> *>(t->hermes_live_stats)) live->clear();

    char hermes_log_path[MAX_PATH_LENGTH];
    snprintf(hermes_log_path, sizeof(hermes_log_path),
             "%s/%s/hermes/restricted/play.log.enc", // Encrypted log file
             t->saves_path, t->world_name);
    // Opened only to confirm it exists, then closed again right away - the readers reopen it
    // per call so the world folder is never held open (see hermes_open_log).
    FILE *f = fopen(hermes_log_path, "rb");
    if (f) {
        fclose(f);
        strncpy(t->hermes_log_path, hermes_log_path, MAX_PATH_LENGTH - 1);
        t->hermes_log_path[MAX_PATH_LENGTH - 1] = '\0';
        t->hermes_file_offset = 0; // start from beginning on new world, then it appends
        t->hermes_active = true;
        strncpy(t->hermes_world_name, t->world_name, MAX_PATH_LENGTH - 1);
        t->hermes_world_name[MAX_PATH_LENGTH - 1] = '\0';
        log_message(LOG_INFO, "[TRACKER - HERMES] Detected play.log.enc at: %s\n", hermes_log_path);
    }
    // If the file is not there yet (Hermes hasn't created it), leave hermes_active
    // false and hermes_world_name cleared so the next update retries the open.
}

void tracker_reinit_paths(Tracker *t, const AppSettings *settings) {
    if (!t || !settings) return;

    // Copy the template and lang paths (legacy snapshot paths are per-player, built on demand)
    strncpy(t->advancement_template_path, settings->template_path, MAX_PATH_LENGTH - 1);
    t->advancement_template_path[MAX_PATH_LENGTH - 1] = '\0';
    strncpy(t->lang_path, settings->lang_path, MAX_PATH_LENGTH - 1);
    t->lang_path[MAX_PATH_LENGTH - 1] = '\0';
    strncpy(t->layout_path, settings->layout_path, MAX_PATH_LENGTH - 1);
    t->layout_path[MAX_PATH_LENGTH - 1] = '\0';


    MC_Version version = settings_get_version_from_string(settings->version_str);

    // Saves path should either be fixed_world_path or manual_saves_path
    const char *path_arg = (settings->path_mode == PATH_MODE_FIXED_WORLD)
                               ? settings->fixed_world_path
                               : settings->manual_saves_path;
    if (get_saves_path(t->saves_path, MAX_PATH_LENGTH, settings->path_mode, path_arg)) {
        log_message(LOG_INFO, "[TRACKER] Using saves path: %s\n", t->saves_path);


        // Find the specific world files using the correct flag

        // If using StatsPerWorld Mod on a legacy version trick the path finder
        // into looking for the stats file per world, still looking for IDs though in .dat file
        find_player_data_files(
            t->saves_path,
            version,
            settings->using_stats_per_world_legacy, // This toggles if StatsPerWorld mod is enabled, see above
            settings,
            t->world_name,
            t->advancements_path,
            t->stats_path,
            t->unlocks_path,
            MAX_PATH_LENGTH);

        // Hermes Live-Update Detection ---
        // Force a re-detect: clear the remembered world so the helper reopens
        // even if the world name happens to match a previously open handle.
        t->hermes_world_name[0] = '\0';
        tracker_refresh_hermes_log(t, settings);
    } else {
        // Only log at ERROR level once; use INFO for the common "MC not running" case
        // to avoid spam when PATH_MODE_INSTANCE is active with no game open.
        if (settings->path_mode == PATH_MODE_INSTANCE) {
            log_message(LOG_INFO, "[TRACKER] No instance saves path found (Minecraft not running?).\n");
        } else {
            log_message(LOG_ERROR, "[TRACKER] CRITICAL: Failed to get saves path.\n");
        }

        // Ensure paths are empty
        t->saves_path[0] = '\0';
        t->world_name[0] = '\0';
        t->advancements_path[0] = '\0';
        t->stats_path[0] = '\0';
        t->unlocks_path[0] = '\0';
    }
}

// --- Helper for compare ---
static bool json_objects_differ(cJSON *obj1, cJSON *obj2) {
    if (obj1 == obj2) return false;
    if (!obj1 || !obj2) return true; // One exists, the other doesn't

    char *s1 = cJSON_PrintUnformatted(obj1);
    char *s2 = cJSON_PrintUnformatted(obj2);

    bool diff = true;
    if (s1 && s2) {
        diff = (strcmp(s1, s2) != 0);
    }

    if (s1) free(s1);
    if (s2) free(s2);
    return diff;
}


// =============================================================================
//  HERMES MOD LIVE-UPDATE SUPPORT FUNCTIONS
// =============================================================================

/**
 * Converts a modern Hermes stat key to category + item keys.
 *
 * Hermes format:  "minecraft.picked_up:minecraft.oak_log"
 * Output:          h_cat  = "minecraft:picked_up"
 *                  h_item = "minecraft:oak_log"
 *
 * These match TrackableItem::stat_category_key / stat_item_key, which are
 * populated at load time by splitting root_name on '/'.
 *
 * Hermes only exists for 1.14+, so every key has this form; returns false for anything else.
 */
static bool hermes_parse_stat_key(const char *hermes_key,
                                  char *h_cat, char *h_item,
                                  size_t buf_size) {
    const char *colon = strchr(hermes_key, ':');
    if (!colon) return false;

    size_t cat_len = (size_t) (colon - hermes_key);
    if (cat_len == 0 || cat_len >= buf_size) return false;
    strncpy(h_cat, hermes_key, cat_len);
    h_cat[cat_len] = '\0';
    char *dot = strchr(h_cat, '.');
    if (dot) *dot = ':'; // "minecraft.picked_up" → "minecraft:picked_up"

    const char *item_start = colon + 1;
    if (*item_start == '\0') return false;
    strncpy(h_item, item_start, buf_size - 1);
    h_item[buf_size - 1] = '\0';
    dot = strchr(h_item, '.');
    if (dot) *dot = ':'; // "minecraft.oak_log" → "minecraft:oak_log"

    return true;
}


// Remembers a stat event from the local player under the template's spelling of the stat.
static void hermes_store_live_stat(Tracker *t, const cJSON *data) {
    auto *live = static_cast<std::unordered_map<std::string, double> *>(t->hermes_live_stats);
    cJSON *stat_key_json = cJSON_GetObjectItem(data, "stat");
    cJSON *value_json = cJSON_GetObjectItem(data, "value");
    if (!live || !cJSON_IsString(stat_key_json) || !cJSON_IsNumber(value_json)) return;
    char h_cat[192], h_item[192];
    if (!hermes_parse_stat_key(stat_key_json->valuestring, h_cat, h_item, sizeof(h_cat))) return;
    (*live)[std::string(h_cat) + "/" + h_item] = value_json->valuedouble;
}

// Whether a multi-stage stat stage tracks the stat a Hermes event just reported: the stage spells the
// stat "category/item" and is matched against the event's already-split halves.
static bool hermes_stat_key_matches(const char *stage_root, const char *h_cat, const char *h_item) {
    if (!stage_root || stage_root[0] == '\0') return false;

    const char *slash = strchr(stage_root, '/');
    if (!slash) return false;

    char s_cat[192], s_item[192];
    size_t cat_len = (size_t) (slash - stage_root);
    if (cat_len == 0 || cat_len >= sizeof(s_cat)) return false;

    strncpy(s_cat, stage_root, cat_len);
    s_cat[cat_len] = '\0';
    strncpy(s_item, slash + 1, sizeof(s_item) - 1);
    s_item[sizeof(s_item) - 1] = '\0';

    return strcmp(s_cat, h_cat) == 0 && strcmp(s_item, h_item) == 0;
}

/**
 * Applies a single Hermes "stat" event to in-memory template data.
 *
 * The key is parsed into category/item and matched via stat_category_key / stat_item_key on
 * TrackableItem.
 *
 * After updating criteria, recalculates category-level completion counters.
 * Also updates the active SUBGOAL_STAT stage in any multi-stage goal.
 *
 * Returns true if at least one in-memory value changed.
 */
static bool hermes_apply_stat_event(Tracker *t, const AppSettings *settings, const cJSON *data,
                                    bool skip_multi_stage = false,
                                    const char *player_uuid = nullptr) {
    cJSON *stat_key_json = cJSON_GetObjectItem(data, "stat");
    cJSON *value_json = cJSON_GetObjectItem(data, "value");

    if (!cJSON_IsString(stat_key_json) || !cJSON_IsNumber(value_json))
        return false;

    const char *hermes_key = stat_key_json->valuestring;
    int new_value = (int) value_json->valuedouble;

    char h_cat[192], h_item[192];
    if (!hermes_parse_stat_key(hermes_key, h_cat, h_item, sizeof(h_cat))) return false;

    bool changed = false;

    // --- Stat categories / criteria ---
    for (int i = 0; i < t->template_data->stat_count; i++) {
        TrackableCategory *stat_cat = t->template_data->stats[i];
        if (!stat_cat) continue;

        bool cat_changed = false;

        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub = stat_cat->criteria[j];
            if (!sub || sub->calc) continue;

            if (sub->stat_category_key[0] == '\0' || strcmp(sub->stat_category_key, h_cat) != 0 ||
                strcmp(sub->stat_item_key, h_item) != 0)
                continue;

            // Hermes value is always the cumulative total for one player.
            // In singleplayer: overwrite directly (only one player).
            // In coop HIGHEST mode: only apply if higher (preserves max across players).
            if (new_value <= sub->progress) continue;
            sub->progress = new_value;
            if (player_uuid && player_uuid[0] != '\0') {
                strncpy(sub->highest_contributor_uuid, player_uuid,
                        sizeof(sub->highest_contributor_uuid) - 1);
                sub->highest_contributor_uuid[sizeof(sub->highest_contributor_uuid) - 1] = '\0';
            }

            if (!sub->is_manually_completed) {
                if (sub->goal > 0) sub->done = (sub->progress >= sub->goal);
                else if (sub->goal == -1) sub->done = false; // infinite counter
            }

            cat_changed = true;
            changed = true;
        }

        if (cat_changed) {
            int completed = 0;
            for (int j = 0; j < stat_cat->criteria_count; j++) {
                if (stat_cat->criteria[j] && stat_cat->criteria[j]->done)
                    completed++;
            }
            stat_cat->completed_criteria_count = completed;

            if (!stat_cat->is_manually_completed) {
                stat_cat->done = (stat_cat->criteria_count > 0 &&
                                  completed >= stat_cat->criteria_count);
            }
        }
    }

    // --- Active SUBGOAL_STAT stage in multi-stage goals ---
    // In coop HOST mode, multi-stage stages are handled by the cumulative function
    // (always summed across players, independent of the stat merge setting).
    //
    // Whose data this is matters: the per-player snapshot path loads another player's state into the
    // template and applies their events through here, so zero points key off the event's own player
    // and only fall back to the local one when the caller did not name anybody (solo tracking).
    const char *event_uuid = (player_uuid && player_uuid[0] != '\0')
                                 ? player_uuid
                                 : (settings ? settings->local_player.uuid : "");
    if (!skip_multi_stage) {
        for (int i = 0; i < t->template_data->multi_stage_goal_count; i++) {
            MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
            if (!goal) continue;
            if (goal->current_stage >= goal->stage_count) continue;

            // Every stat stage of this goal that tracks the event's stat gets this player's value
            // refreshed, not just the active one. Between game saves Hermes is the only live source,
            // so a stage entered later would otherwise take its zero point from whatever the last save
            // reported - or, with nothing read at all, have nothing to take and sit at 0 until the
            // next save. Only the active stage turns that value into progress, below.
            for (int j = 0; j < goal->stage_count; j++) {
                SubGoal *s = goal->stages[j];
                if (!ms_stage_baseline_active(s)) continue;
                if (!hermes_stat_key_matches(s->root_name, h_cat, h_item)) continue;
                int seen = 0;
                if (ms_stat_raw_for_player(t, event_uuid, goal, s, &seen) && new_value <= seen) continue;
                coop_record_stat_stage_raw(t, event_uuid, goal, s, new_value);
            }

            bool any_stage_matched = false;
            for (int j = goal->current_stage; j < goal->stage_count; j++) {
                SubGoal *stage = goal->stages[j];
                if (!stage || stage->type != SUBGOAL_STAT) continue;
                if (!hermes_stat_key_matches(stage->root_name, h_cat, h_item)) continue;
                any_stage_matched = true;

                // Hermes reports the stat's raw value, so it converts exactly as the disk path does. The
                // conversion is keyed to the player this event (and the loaded view) belongs to, never to
                // whoever happens to be the local player. A later stage counting from when it is reached
                // stays at 0 here until the goal gets to it.
                bool counting = true;
                int effective = ms_stat_progress_for_player(t, event_uuid, goal, stage, new_value, &counting);
                stage->stat_counting = counting;
                if (effective > stage->current_stat_progress) {
                    stage->current_stat_progress = effective;
                    changed = true;
                }
            }
            if (!any_stage_matched) continue;

            // A stage finished ahead of the goal is skipped once everything before it is done.
            int landed = ms_stage_from_known_state(t->template_data, goal);
            if (landed > goal->current_stage) {
                goal->current_stage = landed;
                changed = true;
                log_message(LOG_INFO,
                            "[TRACKER - HERMES] Multi-stage goal '%s' advanced to stage %d.\n",
                            goal->root_name, goal->current_stage);
                // The stage just entered takes its zero point from the live value kept above, so
                // it starts counting on the very next Hermes event instead of waiting for a save.
                if (ms_capture_stat_baseline(t, event_uuid, goal)) {
                    t->stat_stage_baselines_dirty = true;
                }
            }
        }
    }

    return changed;
}


/**
 * Applies a single Hermes "stat" event using CUMULATIVE (sum) merge logic.
 * Instead of setting the stat value directly, this tracks each player's last-known
 * value and applies only the delta to the merged template_data.
 *
 * Example: Player A had 45, now reports 50. Delta = +5. Merged total increases by 5.
 * This preserves the sum across all players even though events arrive one at a time.
 *
 * The per-player cache key is "uuid:stat_key" (or "?:stat_key" if UUID unavailable).
 * The cache is cleared each time the file-based merge runs (authoritative reset).
 */
static bool hermes_apply_stat_event_cumulative(Tracker *t, const cJSON *data,
                                               const char *player_uuid,
                                               bool multi_stage_only = false) {
    cJSON *stat_key_json = cJSON_GetObjectItem(data, "stat");
    cJSON *value_json = cJSON_GetObjectItem(data, "value");

    if (!cJSON_IsString(stat_key_json) || !cJSON_IsNumber(value_json))
        return false;

    const char *hermes_key = stat_key_json->valuestring;
    int new_value = (int) value_json->valuedouble;

    auto *cache = static_cast<std::unordered_map<std::string, int> *>(t->hermes_coop_stat_cache);
    if (!cache) return false;

    // Build the cache key: "uuid:stat_key"
    std::string cache_key = (player_uuid ? player_uuid : "?");
    cache_key += ':';
    cache_key += hermes_key;

    // Look up old value and compute delta
    int old_value = 0;
    auto it = cache->find(cache_key);
    if (it != cache->end()) {
        old_value = it->second;
    }
    int delta = new_value - old_value;

    // Skip stale / rewinding values. Live Hermes stats are monotonically
    // non-decreasing per player, so a negative delta here only happens when
    // replaying old events whose totals are already baked into the disk
    // baseline we just reseeded the cache from. Applying them would wrongly
    // subtract from the merged cumulative sum.
    if (delta < 0) return false;

    (*cache)[cache_key] = new_value;

    if (delta == 0) return false;

    char h_cat[192], h_item[192];
    if (!hermes_parse_stat_key(hermes_key, h_cat, h_item, sizeof(h_cat))) return false;

    bool changed = false;

    // Regular stat categories (skip when only processing multi-stage stages)
    if (!multi_stage_only) {
        for (int i = 0; i < t->template_data->stat_count; i++) {
            TrackableCategory *stat_cat = t->template_data->stats[i];
            if (!stat_cat) continue;

            bool cat_changed = false;

            for (int j = 0; j < stat_cat->criteria_count; j++) {
                TrackableItem *sub = stat_cat->criteria[j];
                if (!sub || sub->calc) continue;

                if (sub->stat_category_key[0] == '\0' || strcmp(sub->stat_category_key, h_cat) != 0 ||
                    strcmp(sub->stat_item_key, h_item) != 0)
                    continue;

                // Add the delta to the merged cumulative total
                sub->progress += delta;

                if (!sub->is_manually_completed) {
                    if (sub->goal > 0) sub->done = (sub->progress >= sub->goal);
                    else if (sub->goal == -1) sub->done = false;
                }

                cat_changed = true;
                changed = true;
            }

            if (cat_changed) {
                int completed = 0;
                for (int j = 0; j < stat_cat->criteria_count; j++) {
                    if (stat_cat->criteria[j] && stat_cat->criteria[j]->done)
                        completed++;
                }
                stat_cat->completed_criteria_count = completed;

                if (!stat_cat->is_manually_completed) {
                    stat_cat->done = (stat_cat->criteria_count > 0 &&
                                      completed >= stat_cat->criteria_count);
                }
            }
        }
    } // end if (!multi_stage_only)

    // Multi-stage goals with CUMULATIVE: also use delta
    for (int i = 0; i < t->template_data->multi_stage_goal_count; i++) {
        MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
        if (!goal) continue;
        if (goal->current_stage >= goal->stage_count) continue;

        bool any_stage_matched = false;
        for (int j = goal->current_stage; j < goal->stage_count; j++) {
            SubGoal *stage = goal->stages[j];
            if (!stage || stage->type != SUBGOAL_STAT) continue;

            if (!hermes_stat_key_matches(stage->root_name, h_cat, h_item)) continue;
            any_stage_matched = true;

            // The delta is already a count of what just happened, so it lands on the stage's total
            // whether or not the stage counts from when it was reached. The player's own value moves with
            // it, so the zero point taken for a stage reached next is current rather than a save old.
            // A later stage that counts from when it is reached only moves the player's own value: it
            // has counted nothing yet.
            bool reached = (j <= ms_reached_last(goal, goal->current_stage));
            if (reached || !ms_stage_baseline_active(stage)) {
                stage->current_stat_progress += delta;
            }
            if (ms_stage_baseline_active(stage)) {
                auto *baselines = stat_stage_baseline_map(t);
                if (baselines) {
                    auto it = baselines->find(stat_stage_key(player_uuid, goal, stage));
                    if (it != baselines->end()) it->second.raw += delta;
                }
            }
            changed = true;
        }
        if (!any_stage_matched) continue;

        // A stage finished ahead of the goal is skipped once everything before it is done.
        int landed = ms_stage_from_known_state(t->template_data, goal);
        if (landed > goal->current_stage) {
            goal->current_stage = landed;
            log_message(LOG_INFO,
                        "[TRACKER - HERMES] Multi-stage goal '%s' advanced to stage %d (cumulative).\n",
                        goal->root_name, goal->current_stage);
            // Everyone contributing to the stage just entered starts at 0 from here, instead of
            // waiting for the next game save.
            coop_apply_stat_stage_baselines(t, goal, goal->current_stage);
        }
    }

    return changed;
}


// Which progress a live Hermes stat event recomputes for a Calculated Stat.
enum CalcEventView {
    CALC_VIEW_SOLO, // Singleplayer: the stat's own ingredient values
    CALC_VIEW_PLAYER, // Co-op: one player's snapshot, that player's values only
    CALC_VIEW_MERGED_HIGHEST, // Co-op merged view: the highest player's result
    CALC_VIEW_MERGED_SUM // Co-op merged view: every player's result added up
};

/**
 * Applies a Hermes "stat" event to every Calculated Stat that has the stat as an ingredient.
 * The ingredient keeps the higher of its stored and reported value; the result is recomputed and
 * may go down (e.g. blocks placed). Returns true if a Calculated Stat's progress changed.
 */
static bool hermes_apply_calc_stat_event(Tracker *t, const cJSON *data, const char *player_uuid,
                                         CalcEventView view) {
    cJSON *stat_key_json = cJSON_GetObjectItem(data, "stat");
    cJSON *value_json = cJSON_GetObjectItem(data, "value");
    if (!cJSON_IsString(stat_key_json) || !cJSON_IsNumber(value_json)) return false;

    const char *hermes_key = stat_key_json->valuestring;
    const double new_value = value_json->valuedouble;
    char h_cat[192], h_item[192];
    if (!hermes_parse_stat_key(hermes_key, h_cat, h_item, sizeof(h_cat))) return false;

    CalcPlayerValues *player = (view == CALC_VIEW_SOLO) ? nullptr : calc_player_values(t, player_uuid);
    if (view != CALC_VIEW_SOLO && !player) return false;

    bool changed = false;
    for (int i = 0; i < t->template_data->stat_count; i++) {
        TrackableCategory *stat_cat = t->template_data->stats[i];
        if (!stat_cat) continue;
        bool cat_changed = false;

        for (int j = 0; j < stat_cat->criteria_count; j++) {
            TrackableItem *sub = stat_cat->criteria[j];
            if (!sub || !sub->calc) continue;
            CalcStat *calc = sub->calc;

            bool matched = false;
            for (int k = 0; k < calc->ingredient_count; k++) {
                CalcIngredient *ing = &calc->ingredients[k];
                if (ing->stat_category_key[0] == '\0' || strcmp(ing->stat_category_key, h_cat) != 0 ||
                    strcmp(ing->stat_item_key, h_item) != 0)
                    continue;
                matched = true;
                if (view == CALC_VIEW_SOLO) {
                    if (new_value > ing->value) ing->value = new_value;
                } else {
                    double &slot = player->raw[ing->root_name];
                    if (new_value > slot) slot = new_value;
                }
            }
            if (!matched) continue;

            const char *contributor = nullptr;
            int progress;
            switch (view) {
                case CALC_VIEW_SOLO:
                    progress = calc_stat_progress(calc);
                    break;
                case CALC_VIEW_PLAYER:
                    progress = calc_stat_progress_for_player(calc, player);
                    break;
                case CALC_VIEW_MERGED_HIGHEST:
                    progress = calc_stat_progress_merged(t, calc, COOP_STAT_HIGHEST, &contributor);
                    break;
                default:
                    progress = calc_stat_progress_merged(t, calc, COOP_STAT_CUMULATIVE, nullptr);
                    break;
            }
            if (contributor) {
                strncpy(sub->highest_contributor_uuid, contributor, sizeof(sub->highest_contributor_uuid) - 1);
                sub->highest_contributor_uuid[sizeof(sub->highest_contributor_uuid) - 1] = '\0';
            }
            if (progress == sub->progress) continue;
            sub->progress = progress;

            if (!sub->is_manually_completed) {
                if (sub->goal > 0) sub->done = (sub->progress >= sub->goal);
                else if (sub->goal == -1) sub->done = false;
            }
            cat_changed = true;
            changed = true;
        }

        if (cat_changed) {
            int completed = 0;
            for (int j = 0; j < stat_cat->criteria_count; j++) {
                if (stat_cat->criteria[j] && stat_cat->criteria[j]->done) completed++;
            }
            stat_cat->completed_criteria_count = completed;
            if (!stat_cat->is_manually_completed) {
                stat_cat->done = (stat_cat->criteria_count > 0 && completed >= stat_cat->criteria_count);
            }
        }
    }
    return changed;
}


/**
 * Applies a single Hermes "advancement" event to in-memory template data.
 *
 * The Hermes event contains:
 *   "id"            - the advancement/achievement root_name
 *   "criterion_name"- the specific criterion that was earned
 *   "completed"     - whether the entire advancement is now complete
 *
 * We mark the criterion done and, if completed == true, mark the whole
 * category done and update the completion counter.
 *
 * We deliberately do NOT unmark anything here. Revocations (/advancement revoke)
 * are not applied in-memory from Hermes — they self-correct on the next
 * dmon-triggered game save when tracker_update() does a full re-read from disk.
 * The replay path additionally refuses to re-apply events the game files have
 * already persisted (see hermes_process_decrypted_line), so a revoked advancement
 * stays revoked once Minecraft writes it out.
 *
 * merged_view says which template_data this is running against, which only matters for the zero
 * point of a stat stage the goal steps onto here. False is one player's own state (singleplayer, or
 * a per-player snapshot loaded for the event's player): that one player gets the zero point. True is
 * the lobby's merged view, where a multi-stage stat stage is the sum across players, so every player
 * contributing to the stage gets one - the same split the stat path gets from having
 * hermes_apply_stat_event and hermes_apply_stat_event_cumulative as separate functions.
 *
 * Returns true if at least one in-memory value changed.
 */
static bool hermes_apply_advancement_event(Tracker *t, const AppSettings *settings, const cJSON *data,
                                           const char *player_uuid = nullptr,
                                           bool merged_view = false) {
    cJSON *id_json = cJSON_GetObjectItem(data, "id");
    cJSON *criterion_json = cJSON_GetObjectItem(data, "criterion_name");
    cJSON *completed_json = cJSON_GetObjectItem(data, "completed");

    if (!cJSON_IsString(id_json)) return false;

    const char *adv_id = id_json->valuestring;
    const char *criterion_name = cJSON_IsString(criterion_json) ? criterion_json->valuestring : nullptr;
    bool adv_completed = cJSON_IsTrue(completed_json);

    bool changed = false;

    for (int i = 0; i < t->template_data->advancement_count; i++) {
        TrackableCategory *adv = t->template_data->advancements[i];
        if (!adv) continue;
        if (strcmp(adv->root_name, adv_id) != 0) continue;

        // Found the matching advancement/achievement.

        // Mark the specific criterion done if one was reported and we have criteria.
        if (criterion_name && adv->criteria_count > 0) {
            for (int j = 0; j < adv->criteria_count; j++) {
                TrackableItem *crit = adv->criteria[j];
                if (!crit) continue;
                if (strcmp(crit->root_name, criterion_name) != 0) continue;

                if (!crit->done) {
                    crit->done = true;
                    changed = true;
                }
                break;
            }
            // Re-collapse groups so siblings of the just-completed criterion get marked
            // done (and the unit count is correct, not raw-incremented).
            adv->completed_criteria_count = tracker_collapse_advancement_groups(adv);

            // Coop: stamp the completing player's face the instant a criterion lands, so the
            // contributor face shows during live Hermes tracking instead of only after the next disk
            // save reseeds it via coop_merge_advancements_modern. Skip if the advancement is assigned
            // to another player, and never override a face already claimed. Harmless in singleplayer
            // (player_uuid is empty); the merged-snapshot path passes no uuid, so its "best player"
            // scan still owns the face there.
            if (player_uuid && player_uuid[0] != '\0' && adv->first_contributor_uuid[0] == '\0' &&
                coop_assignment_role(adv, player_uuid) != ASSIGN_SKIP) {
                strncpy(adv->first_contributor_uuid, player_uuid,
                        sizeof(adv->first_contributor_uuid) - 1);
                adv->first_contributor_uuid[sizeof(adv->first_contributor_uuid) - 1] = '\0';
            }
        }

        // If Hermes says the whole advancement is now complete, mark it so.
        if (adv_completed && !adv->done && !adv->is_manually_completed) {
            if (adv->criteria_count == 0 && player_uuid && player_uuid[0] != '\0' &&
                adv->first_contributor_uuid[0] == '\0') {
                strncpy(adv->first_contributor_uuid, player_uuid,
                        sizeof(adv->first_contributor_uuid) - 1);
                adv->first_contributor_uuid[sizeof(adv->first_contributor_uuid) - 1] = '\0';
            }
            adv->done = true;

            // Only count non-recipe advancements toward the completion counter.
            if (!adv->is_recipe) {
                t->template_data->advancements_completed_count++;
            }
            changed = true;
        }

        // Mark all_template_criteria_met if every progress unit is done (group-collapsed).
        if (adv->criteria_progress_total > 0 &&
            adv->completed_criteria_count >= adv->criteria_progress_total) {
            adv->all_template_criteria_met = true;
        }

        break; // root_name is unique, no need to keep searching.
    }


    // -----------------------------------------------------------------------
    // Multi-stage goals: advance any active SUBGOAL_ADVANCEMENT or
    // SUBGOAL_CRITERION stage that matches this event.
    //
    // SUBGOAL_ADVANCEMENT: stage->root_name is the advancement id.
    //   Completes when Hermes reports that advancement as completed.
    //
    // SUBGOAL_CRITERION: stage->parent_advancement is the advancement id,
    //   stage->root_name is the criterion name.
    //   Completes when Hermes reports that specific criterion being earned.
    //   Note: criterion events always arrive before the parent advancement
    //   completion event, so we handle them here independently.
    // -----------------------------------------------------------------------

    // Whose data this is, for the zero point of a stat stage the goal may step onto below. Same rule
    // as the stat path: the event's own player, falling back to the local one when the caller named
    // nobody (solo tracking).
    const char *event_uuid = (player_uuid && player_uuid[0] != '\0')
                                 ? player_uuid
                                 : (settings ? settings->local_player.uuid : "");
    for (int i = 0; i < t->template_data->multi_stage_goal_count; i++) {
        MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
        if (!goal) continue;
        if (goal->current_stage >= goal->stage_count) continue;

        // Every stage the event satisfies is recorded, not just the one the goal stands on, so a stage
        // finished ahead of the goal is skipped right away instead of after the next game save.
        bool any_stage_completed = false;
        for (int j = goal->current_stage; j < goal->stage_count; j++) {
            SubGoal *stage = goal->stages[j];
            if (!stage) continue;

            bool stage_completed = false;
            if (stage->type == SUBGOAL_ADVANCEMENT) {
                // The stage root_name is the advancement id we are waiting for.
                if (adv_completed && strcmp(stage->root_name, adv_id) == 0)
                    stage_completed = true;
            } else if (stage->type == SUBGOAL_CRITERION && criterion_name) {
                // Both the parent advancement and the specific criterion must match.
                if (strcmp(stage->parent_advancement, adv_id) == 0 &&
                    strcmp(stage->root_name, criterion_name) == 0)
                    stage_completed = true;
            }
            if (!stage_completed || stage->game_trigger_met) continue;

            // Record the game trigger so a later recalculation (which re-derives current_stage) keeps
            // this stage complete instead of regressing it.
            stage->game_trigger_met = true;
            any_stage_completed = true;
            changed = true;
        }
        if (!any_stage_completed) continue;

        int landed = ms_stage_from_known_state(t->template_data, goal);
        if (landed > goal->current_stage) {
            goal->current_stage = landed;
            log_message(LOG_INFO,
                        "[TRACKER - HERMES] Multi-stage goal '%s' advanced to stage %d via advancement event.\n",
                        goal->root_name, goal->current_stage);
            // The stage just entered takes its zero point now, from the value that stat was last
            // seen at, exactly as the stat path does when a stat stage advances the goal. Without
            // this a stage counting from when it was reached has no zero point, so it reports 0 for
            // every Hermes event until the next game save hands it one.
            if (merged_view) {
                // The merged stage is the lobby's sum, so everyone contributing to it gets a zero
                // point, not just whoever set this event off, and the stage's total is rebuilt from
                // all of them. Same call the cumulative stat path makes when it advances a goal.
                coop_apply_stat_stage_baselines(t, goal, goal->current_stage);
            } else if (ms_capture_stat_baseline(t, event_uuid, goal)) {
                t->stat_stage_baselines_dirty = true;
            }
        }
    }

    return changed;
}


void tracker_recalculate_progress(Tracker *t, const AppSettings *settings) {
    if (!t || !t->template_data) return;
    MC_Version version = settings_get_version_from_string(settings->version_str); {
        bool changed;
        int guard = 0;
        do {
            changed = tracker_update_custom_goal_linked_goals(t);
            changed |= tracker_update_stat_linked_goals(t);
            changed |= tracker_update_counter_goals(t);
            changed |= tracker_update_multi_stage_linked_goals(t);
        } while (changed && ++guard < 32);
    }
    bool was_completed = t->template_data->run_completed;
    tracker_calculate_overall_progress(t, version, settings);

    // This is the live path: progress changed between game saves, so the play time frozen by the
    // call above is the one from the last save, not the one the run actually ended on. Mark it
    // provisional so the next save re-latches it (see tracker_refresh_igt).
    if (!was_completed && t->template_data->run_completed && settings_hermes_enabled(settings)) {
        t->template_data->frozen_ticks_pending = true;
    }

    // Also try SpeedrunIGT's record right away; if the mod hasn't written it yet, the
    // save-driven rebuilds keep retrying.
    tracker_refresh_igt(t, settings);
}


// Defined in main.cpp. Shared so the host-side Hermes path can update the
// per-player and merged snapshot caches directly without re-reading disk.
extern size_t serialize_template_data(TemplateData *td, char *buffer);

extern bool merge_coop_progress(const char *buffer, TemplateData *target);


// Apply a single Hermes event to (a) the source player's snapshot and (b) the
// merged snapshot, then restore the currently-displayed view into
// t->template_data based on the dropdown selection. Returns true if any
// snapshot actually changed.
//
// Rationale: the host sees Hermes events from every player in the lobby (LAN
// games route everyone's stats through the host's world). Applying those events
// directly to t->template_data made the currently-visible view drift regardless
// of which player the dropdown had selected. The snapshots are authoritative
// per-player state; template_data is just a display buffer rebuilt from them.
static bool hermes_apply_event_to_coop_snapshots(
    Tracker *t, const AppSettings *settings,
    int player_idx, int ghost_idx, const char *source_uuid,
    const char *event_type, const cJSON *data,
    char *workbuf, size_t workbuf_size) {
    if (!t || !t->template_data || !settings || !workbuf) return false;

    bool is_stat = (strcmp(event_type, "stat") == 0);
    bool is_adv = (strcmp(event_type, "advancement") == 0);
    if (!is_stat && !is_adv) return false;

    bool any_changed = false;

    // Select the source player's snapshot slot — a live roster player or a ghost.
    char **src_snap = nullptr;
    size_t *src_snap_size = nullptr;
    if (ghost_idx >= 0 && ghost_idx < COOP_MAX_LOBBY) {
        src_snap = &t->coop_ghost_snapshots[ghost_idx];
        src_snap_size = &t->coop_ghost_snapshot_sizes[ghost_idx];
    } else if (player_idx >= 0 && player_idx < MAX_COOP_PLAYERS) {
        src_snap = &t->coop_player_snapshots[player_idx];
        src_snap_size = &t->coop_player_snapshot_sizes[player_idx];
    }

    // 1. Per-player snapshot: single-player semantics (highest-wins for stats).
    if (src_snap && *src_snap && *src_snap_size >= sizeof(TemplateData)) {
        if (merge_coop_progress(*src_snap, t->template_data)) {
            bool changed = false;
            if (is_stat) {
                // This is that player's own snapshot loaded into the template, so the event is
                // attributed to them - not to whoever is running Advancely.
                changed = hermes_apply_stat_event(t, settings, data, false, source_uuid);
                if (hermes_apply_calc_stat_event(t, data, source_uuid, CALC_VIEW_PLAYER)) changed = true;
            } else {
                changed = hermes_apply_advancement_event(t, settings, data, source_uuid);
            }
            if (changed) {
                tracker_recalculate_progress(t, settings);
                size_t new_size = serialize_template_data(t->template_data, workbuf);
                if (new_size > 0 && new_size <= workbuf_size) {
                    char *new_buf = (char *) realloc(*src_snap, new_size);
                    if (new_buf) {
                        memcpy(new_buf, workbuf, new_size);
                        *src_snap = new_buf;
                        *src_snap_size = new_size;
                        any_changed = true;
                    }
                }
            }
        }
    }

    // 2. Merged snapshot: coop_stat_merge-aware. Relies on the per-UUID delta
    //    cache (seeded from disk during tracker_update_coop_merged) so repeat
    //    events from the same player advance the merged total correctly.
    if (t->coop_merged_snapshot && t->coop_merged_snapshot_size >= sizeof(TemplateData)) {
        if (merge_coop_progress(t->coop_merged_snapshot, t->template_data)) {
            bool changed = false;
            const char *ev_uuid = source_uuid;
            if (is_stat) {
                if (settings->coop_stat_merge == COOP_STAT_CUMULATIVE) {
                    changed = hermes_apply_stat_event_cumulative(t, data, ev_uuid, false);
                    if (hermes_apply_calc_stat_event(t, data, ev_uuid, CALC_VIEW_MERGED_SUM)) changed = true;
                } else {
                    bool c1 = hermes_apply_stat_event(t, settings, data, true, ev_uuid);
                    bool c2 = hermes_apply_stat_event_cumulative(t, data, ev_uuid, true);
                    bool c3 = hermes_apply_calc_stat_event(t, data, ev_uuid, CALC_VIEW_MERGED_HIGHEST);
                    changed = c1 || c2 || c3;
                }
            } else {
                cJSON *id_j = cJSON_GetObjectItem(data, "id");
                const char *adv_id = (id_j && cJSON_IsString(id_j)) ? id_j->valuestring : nullptr;
                TrackableCategory *adv = nullptr;
                int adv_idx = -1;
                if (adv_id) {
                    for (int i = 0; i < t->template_data->advancement_count; i++) {
                        if (strcmp(t->template_data->advancements[i]->root_name, adv_id) == 0) {
                            adv = t->template_data->advancements[i];
                            adv_idx = i;
                            break;
                        }
                    }
                }

                if (adv && adv->criteria_count > 0) {
                    // Let the standard handler update multi-stage goals normally
                    changed = hermes_apply_advancement_event(t, settings, data, nullptr, true);

                    // If this advancement is assigned to a specific player, only that
                    // player's snapshot drives it (mirrors the disk-merge ASSIGN_TAKE
                    // rule). Captured before the scan loop because merge_coop_progress
                    // below overwrites adv->assigned_owner_uuid with each snapshot's value.
                    char assigned_owner[48] = {0};
                    strncpy(assigned_owner, adv->assigned_owner_uuid, sizeof(assigned_owner) - 1);

                    // Overwrite the OR-merged criteria with the "player with most criteria wins" rule
                    int best_count = -1;
                    char best_uuid[48] = {0};
                    bool best_done = false;
                    bool best_all_met = false;
                    bool *best_crit_done = (bool *) malloc(adv->criteria_count * sizeof(bool));

                    if (best_crit_done) {
                        for (int j = 0; j < adv->criteria_count; j++) best_crit_done[j] = false;

                        // Scan both live roster snapshots and ghost snapshots: the
                        // "player with the most criteria" wins the grouped advancement,
                        // and a ghost can be that winner too.
                        const int roster_n = settings->coop_player_count;
                        const int ghost_n = t->coop_ghost_snapshot_count;
                        for (int s = 0; s < roster_n + ghost_n; s++) {
                            bool is_ghost = (s >= roster_n);
                            int local = is_ghost ? (s - roster_n) : s;
                            char *snap = is_ghost
                                             ? t->coop_ghost_snapshots[local]
                                             : t->coop_player_snapshots[local];
                            size_t snap_sz = is_ghost
                                                 ? t->coop_ghost_snapshot_sizes[local]
                                                 : t->coop_player_snapshot_sizes[local];
                            if (!snap || snap_sz < sizeof(TemplateData)) continue;

                            // Resolve this snapshot's player UUID up front so an assigned
                            // advancement can skip every player except its owner.
                            char cur_uuid[48] = {0};
                            if (!is_ghost) {
                                strncpy(cur_uuid, settings->coop_players[local].uuid, sizeof(cur_uuid) - 1);
                            } else if (g_coop_ctx) {
                                SDL_LockMutex(g_coop_ctx->lobby_mutex);
                                if (local < g_coop_ctx->ghost_player_count)
                                    strncpy(cur_uuid, g_coop_ctx->ghost_players[local].uuid, sizeof(cur_uuid) - 1);
                                SDL_UnlockMutex(g_coop_ctx->lobby_mutex);
                            }
                            if (assigned_owner[0] != '\0' && strcmp(cur_uuid, assigned_owner) != 0) {
                                continue; // assigned to someone else
                            }

                            merge_coop_progress(snap, t->template_data);
                            TrackableCategory *p_adv = t->template_data->advancements[adv_idx];
                            if (p_adv->completed_criteria_count > best_count) {
                                best_count = p_adv->completed_criteria_count;
                                best_done = p_adv->done;
                                best_all_met = p_adv->all_template_criteria_met;
                                for (int j = 0; j < p_adv->criteria_count; j++) {
                                    best_crit_done[j] = p_adv->criteria[j]->done;
                                }
                                strncpy(best_uuid, cur_uuid, sizeof(best_uuid) - 1);
                                best_uuid[sizeof(best_uuid) - 1] = '\0';
                            } else if (p_adv->done && !best_done) {
                                best_done = true;
                                best_all_met = true;
                            }
                        }

                        // Restore the merged snapshot and apply the best player's exact state
                        merge_coop_progress(t->coop_merged_snapshot, t->template_data);
                        adv = t->template_data->advancements[adv_idx];

                        adv->completed_criteria_count = (best_count == -1) ? 0 : best_count;
                        adv->done = best_done;
                        adv->all_template_criteria_met = best_all_met;
                        for (int j = 0; j < adv->criteria_count; j++) {
                            adv->criteria[j]->done = best_crit_done[j];
                        }
                        // When assigned, the owner is the sole authority: stamp their
                        // face even at zero criteria (the scan only considered them), so
                        // the selected player always shows. Unassigned (Auto) keeps the
                        // "needs real progress to claim the face" rule (best_count > 0).
                        bool assigned = (assigned_owner[0] != '\0');
                        if (best_uuid[0] != '\0' && (assigned || best_count > 0)) {
                            strncpy(adv->first_contributor_uuid, best_uuid,
                                    sizeof(adv->first_contributor_uuid) - 1);
                            adv->first_contributor_uuid[sizeof(adv->first_contributor_uuid) - 1] = '\0';
                        }

                        free(best_crit_done);

                        // Recalculate global advancement totals
                        t->template_data->advancements_completed_count = 0;
                        t->template_data->completed_criteria_count = 0;
                        for (int i = 0; i < t->template_data->advancement_count; i++) {
                            if (t->template_data->advancements[i]->done && !t->template_data->advancements[i]->
                                is_recipe) {
                                t->template_data->advancements_completed_count++;
                            }
                            t->template_data->completed_criteria_count += t->template_data->advancements[i]->
                                    completed_criteria_count;
                        }
                    }
                } else {
                    // It's a simple advancement with no criteria, regular OR-merge is fine
                    changed = hermes_apply_advancement_event(t, settings, data, ev_uuid, true);
                }
            }
            if (changed) {
                tracker_recalculate_progress(t, settings);
                size_t new_size = serialize_template_data(t->template_data, workbuf);
                if (new_size > 0 && new_size <= workbuf_size) {
                    char *new_buf = (char *) realloc(t->coop_merged_snapshot, new_size);
                    if (new_buf) {
                        memcpy(new_buf, workbuf, new_size);
                        t->coop_merged_snapshot = new_buf;
                        t->coop_merged_snapshot_size = new_size;
                        any_changed = true;
                    }
                }
            }
        }
    }

    // 3. Restore the currently-displayed view so the UI reflects the update.
    int sel = t->selected_coop_player_idx;
    int gsel = t->selected_coop_ghost_idx;
    const char *restore_buf = nullptr;
    if (gsel >= 0 && gsel < COOP_MAX_LOBBY && t->coop_ghost_snapshots[gsel]) {
        restore_buf = t->coop_ghost_snapshots[gsel];
    } else if (sel >= 0 && sel < MAX_COOP_PLAYERS && t->coop_player_snapshots[sel]) {
        restore_buf = t->coop_player_snapshots[sel];
    } else if (t->coop_merged_snapshot) {
        restore_buf = t->coop_merged_snapshot;
    }
    if (restore_buf) {
        merge_coop_progress(restore_buf, t->template_data);
    }

    return any_changed;
}


// Shared per-event dispatch used by both the live Hermes poll
// (tracker_poll_hermes_log) and the rebuild-time replay
// (tracker_hermes_replay_window). Identity filter + apply helpers match
// exactly - any difference between "live" and "replayed" events must live
// in the apply helpers (e.g. the negative-delta guard in
// hermes_apply_stat_event_cumulative), not here. The one dispatch-level
// exception is disk_authoritative: during replay, advancement events the game
// files have already persisted are skipped so revokes stick (see suppress_adv).
//
// *workbuf_ptr is allocated lazily on first snapshot mutation and owned by
// the caller; *snapshots_changed is OR'd (never cleared) when the per-player
// or merged snapshot caches are mutated so the caller can schedule a
// receiver broadcast. Returns true if any state changed.
static bool hermes_process_decrypted_line(
    Tracker *t, const AppSettings *settings,
    const std::string &decrypted,
    char **workbuf_ptr, size_t workbuf_size,
    bool *snapshots_changed,
    bool disk_authoritative = false) {
    cJSON *event = cJSON_ParseWithLength(decrypted.c_str(), decrypted.size());
    if (!event) {
        log_message(LOG_ERROR, "[TRACKER - HERMES] Failed to parse decrypted line (len=%zu)\n",
                    decrypted.size());
        return false;
    }

    cJSON *type_json = cJSON_GetObjectItem(event, "type");
    cJSON *data = cJSON_GetObjectItem(event, "data");

    if (!cJSON_IsString(type_json) || !data) {
        cJSON_Delete(event);
        return false;
    }

    const char *type = type_json->valuestring;

    // --- Player identity filter ---
    // Hermes events include a "player" object with "name" and "uuid".
    // Coop host accepts events from any roster player and remembers which
    // slot they came from so the event applies to that player's snapshot.
    // Singleplayer / receiver accepts only the local player's events.
    // UUID match first (authoritative, case-insensitive), then username.
    const char *event_player_uuid = nullptr;
    int matched_player_idx = -1;
    int matched_ghost_idx = -1;
    cJSON *player_json = cJSON_GetObjectItem(data, "player");
    if (cJSON_IsObject(player_json)) {
        cJSON *uuid_json = cJSON_GetObjectItem(player_json, "uuid");
        cJSON *name_json = cJSON_GetObjectItem(player_json, "name");
        const char *ev_uuid = cJSON_IsString(uuid_json) ? uuid_json->valuestring : nullptr;
        const char *ev_name = cJSON_IsString(name_json) ? name_json->valuestring : nullptr;

        bool player_match = false;

        if (settings->network_mode == NETWORK_HOST && settings->coop_player_count > 0) {
            for (int p = 0; p < settings->coop_player_count; p++) {
                const CoopPlayer *rp = &settings->coop_players[p];
                if (ev_uuid && rp->uuid[0] != '\0' &&
                    strcasecmp(ev_uuid, rp->uuid) == 0) {
                    player_match = true;
                    event_player_uuid = ev_uuid;
                    matched_player_idx = p;
                    break;
                }
                if (!player_match && ev_name && rp->username[0] != '\0' &&
                    strcasecmp(ev_name, rp->username) == 0) {
                    player_match = true;
                    // Use the authoritative roster UUID (the event may omit it).
                    event_player_uuid = rp->uuid[0] != '\0' ? rp->uuid : ev_uuid;
                    matched_player_idx = p;
                    break;
                }
            }
            // Ghost players (disconnected / not-in-lobby but actively playing on the
            // shared world) also emit Hermes events. Accept them so their live
            // progress flows into the merged view, just like a connected player.
            if (!player_match && g_coop_ctx && ev_uuid) {
                SDL_LockMutex(g_coop_ctx->lobby_mutex);
                for (int gi = 0; gi < g_coop_ctx->ghost_player_count; gi++) {
                    if (g_coop_ctx->ghost_players[gi].uuid[0] != '\0' &&
                        strcasecmp(ev_uuid, g_coop_ctx->ghost_players[gi].uuid) == 0) {
                        player_match = true;
                        event_player_uuid = ev_uuid;
                        matched_ghost_idx = gi;
                        break;
                    }
                }
                SDL_UnlockMutex(g_coop_ctx->lobby_mutex);
            }
            if (!player_match) {
                if (settings->local_player.uuid[0] != '\0' && ev_uuid &&
                    strcasecmp(ev_uuid, settings->local_player.uuid) == 0) {
                    player_match = true;
                } else if (settings->local_player.username[0] != '\0' && ev_name &&
                           strcasecmp(ev_name, settings->local_player.username) == 0) {
                    player_match = true;
                }
                if (player_match) {
                    event_player_uuid = settings->local_player.uuid[0] != '\0'
                                            ? settings->local_player.uuid
                                            : ev_uuid;
                }
            }
        } else {
            if (settings->local_player.uuid[0] != '\0' && ev_uuid) {
                player_match = (strcasecmp(ev_uuid, settings->local_player.uuid) == 0);
            }
            if (!player_match && settings->local_player.username[0] != '\0' && ev_name) {
                player_match = (strcasecmp(ev_name, settings->local_player.username) == 0);
            }
            if (player_match) event_player_uuid = ev_uuid;
        }

        if (!player_match) {
            cJSON_Delete(event);
            return false;
        }
    }
    // If no player object, allow it through (older Hermes versions).

    // --- Dispatch event ---
    bool is_coop_host = (settings->network_mode == NETWORK_HOST &&
                         t->hermes_coop_stat_cache);
    bool have_roster_snap = (matched_player_idx >= 0 &&
                             matched_player_idx < MAX_COOP_PLAYERS &&
                             t->coop_player_snapshots[matched_player_idx]);
    bool have_ghost_snap = (matched_ghost_idx >= 0 &&
                            matched_ghost_idx < COOP_MAX_LOBBY &&
                            t->coop_ghost_snapshots[matched_ghost_idx]);
    bool have_snapshots = (have_roster_snap || have_ghost_snap) && t->coop_merged_snapshot;

    bool any_changed = false;

    // --- Disk authority for advancements (replay only) ---
    // The game files are the source of truth. During the post-rebuild replay we must NOT
    // re-apply an advancement event that the game has already written out: if the player
    // revoked an advancement, the freshly-read file no longer contains it, and replaying the
    // old "gained" event would wrongly re-complete it. We compare the event's Hermes timestamp
    // (unix ms) against the last-write time of that player's advancement file: only events that
    // happened AFTER the file was last written are genuine not-yet-autosaved gains worth
    // restoring. The live poll (disk_authoritative == false) always applies events as usual.
    bool suppress_adv = false;
    if (disk_authoritative && strcmp(type, "advancement") == 0) {
        cJSON *time_json = cJSON_GetObjectItem(event, "time");
        long long ev_time_ms = cJSON_IsNumber(time_json) ? (long long) time_json->valuedouble : 0;
        uint64_t adv_mtime_ms = 0;
        bool snapshot_path = is_coop_host && have_snapshots;
        if (snapshot_path) {
            // Coop: this player's own advancement file mtime, keyed by lowercase UUID.
            auto *adv_mtimes = static_cast<std::unordered_map<std::string, uint64_t> *>(t->hermes_adv_mtime_by_uuid);
            if (adv_mtimes && event_player_uuid && event_player_uuid[0] != '\0') {
                std::string key(event_player_uuid);
                for (char &c: key) c = (char) tolower((unsigned char) c);
                auto it = adv_mtimes->find(key);
                if (it != adv_mtimes->end()) adv_mtime_ms = it->second;
            }
        } else {
            // Singleplayer / solo-host direct view.
            adv_mtime_ms = t->hermes_adv_file_mtime_ms;
        }
        // mtime 0 = file missing/unknown: nothing persisted yet, so allow the restore.
        if (adv_mtime_ms != 0 && ev_time_ms != 0 && (uint64_t) ev_time_ms <= adv_mtime_ms) {
            suppress_adv = true;
        }
    }

    if (strcmp(type, "stat") == 0 &&
        (!is_coop_host || (event_player_uuid && settings->local_player.uuid[0] != '\0' &&
                           strcasecmp(event_player_uuid, settings->local_player.uuid) == 0))) {
        hermes_store_live_stat(t, data);
    }

    if (is_coop_host && have_snapshots &&
        (strcmp(type, "stat") == 0 || strcmp(type, "advancement") == 0)) {
        // Per-player isolation path: update the source player's (or ghost's)
        // snapshot and the merged snapshot, then restore the selected view.
        // suppress_adv skips advancements the game files have already persisted.
        if (!suppress_adv) {
            if (!*workbuf_ptr) *workbuf_ptr = (char *) malloc(workbuf_size);
            if (*workbuf_ptr &&
                hermes_apply_event_to_coop_snapshots(t, settings, matched_player_idx,
                                                     matched_ghost_idx, event_player_uuid,
                                                     type, data, *workbuf_ptr, workbuf_size)) {
                any_changed = true;
                if (snapshots_changed) *snapshots_changed = true;
            }
        }
    } else if (strcmp(type, "stat") == 0) {
        if (is_coop_host && settings->coop_stat_merge == COOP_STAT_CUMULATIVE) {
            if (hermes_apply_stat_event_cumulative(t, data, event_player_uuid))
                any_changed = true;
            if (hermes_apply_calc_stat_event(t, data, event_player_uuid, CALC_VIEW_MERGED_SUM)) any_changed = true;
        } else if (is_coop_host) {
            if (hermes_apply_stat_event(t, settings, data, true, event_player_uuid)) any_changed = true;
            if (hermes_apply_stat_event_cumulative(t, data, event_player_uuid, true))
                any_changed = true;
            if (hermes_apply_calc_stat_event(t, data, event_player_uuid, CALC_VIEW_MERGED_HIGHEST))
                any_changed = true;
        } else {
            if (hermes_apply_stat_event(t, settings, data)) any_changed = true;
            if (hermes_apply_calc_stat_event(t, data, nullptr, CALC_VIEW_SOLO)) any_changed = true;
        }
    } else if (strcmp(type, "advancement") == 0) {
        if (!suppress_adv && hermes_apply_advancement_event(t, settings, data, event_player_uuid,
                                                            is_coop_host))
            any_changed = true;
    }
    // ALL OTHER EVENT TYPES ARE IGNORED - speedrun legal this way.

    cJSON_Delete(event);
    return any_changed;
}


// Opens the tracked play.log.enc for one read pass. The handle is deliberately never cached on the
// Tracker: on Windows an open handle denies delete sharing, so holding one makes Minecraft's "Delete
// World" fail on the world Advancely is tracking (and leaves a delete-pending entry that stops the
// folder itself from going away). Callers must fclose what they get back. The read position lives in
// hermes_file_offset, so reopening costs nothing but the open itself.
static FILE *hermes_open_log(const Tracker *t) {
    if (!t || !t->hermes_active || t->hermes_log_path[0] == '\0') return nullptr;
    return fopen(t->hermes_log_path, "rb");
}


void tracker_poll_hermes_log(Tracker *t, const AppSettings *settings) {
    if (!settings_hermes_enabled(settings) || !t->hermes_active)
        return;

    FILE *play_log = hermes_open_log(t);
    if (!play_log) return;

    if (fseek(play_log, t->hermes_file_offset, SEEK_SET) != 0) {
        fclose(play_log);
        return;
    }

    bool any_changed = false;
    bool snapshots_changed = false;
    // Lazily allocated scratch buffer for snapshot re-serialization. Sized to
    // match the broadcast buffer used on the file-merge path.
    char *workbuf = nullptr;
    const size_t workbuf_size = 4 * 1024 * 1024;

    while (true) {
        std::string line_buf;
        char chunk[8192];
        bool newline_found = false;

        // Read chunks until we hit the end of the line or EOF
        while (fgets(chunk, sizeof(chunk), play_log)) {
            line_buf += chunk;
            if (!line_buf.empty() && line_buf.back() == '\n') {
                newline_found = true;
                break;
            }
        }

        if (!newline_found) {
            // Incomplete line - Minecraft is still writing or we reached EOF. Retry next frame.
            // hermes_file_offset still points at the start of this line, so the next pass reads
            // it from the beginning.
            break;
        }

        // Commit read position past this complete line.
        t->hermes_file_offset = ftell(play_log);

        while (!line_buf.empty() && (line_buf.back() == '\n' || line_buf.back() == '\r')) {
            line_buf.pop_back();
        }
        if (line_buf.empty()) continue;

        std::string decrypted = t->hermes_rotator.processLine(line_buf);

        if (hermes_process_decrypted_line(t, settings, decrypted,
                                          &workbuf, workbuf_size, &snapshots_changed)) {
            any_changed = true;
        }
    }

    if (any_changed) {
        // The snapshot path already calls tracker_recalculate_progress inside
        // hermes_apply_event_to_coop_snapshots (per snapshot) and restores the
        // displayed view. Only recalc here for the legacy direct-apply path.
        if (!snapshots_changed) {
            tracker_recalculate_progress(t, settings);
        }
        t->hermes_wants_ipc_flush = true;
        if (snapshots_changed) {
            SDL_SetAtomicInt(&g_coop_broadcast_needed, 1);
        }
    }

    // A stage entered off a Hermes event owns a fresh baseline, and the next full update can be a
    // whole autosave away. Write it now so quitting in between does not lose the zero point.
    if (t->stat_stage_baselines_dirty) {
        tracker_flush_stat_stage_baselines(t);
    }

    if (workbuf) free(workbuf);
    fclose(play_log);
}


// Replay Hermes events from the already-processed portion of the log whose
// "time" field is within window_ms of the newest event's time (window_ms <= 0
// replays all of them). Called after the disk-rebuild path (tracker_update /
// tracker_update_coop_merged + tracker_update_coop_single_player) to restore
// in-memory progress that disk files don't yet reflect because Minecraft's
// autosave hasn't fired.
//
// We read [0, hermes_file_offset) - events past the offset are future events
// that live polling will pick up normally. The window is driven off the
// newest event's time (not wall-clock) so paused / AFK sessions still pick
// the right cutoff. HermesRotator is stateless, so seeking is safe.
//
// A window only ever drops events the safety rules below would have made
// harmless no-ops anyway, and how far back the game files lag is not bounded
// by wall-clock time: with autosave off, Minecraft writes them only when the
// player pauses or quits, so an hour of progress can sit unpersisted. Cutting
// the replay off by age lets that progress vanish on the next rebuild and
// reappear on the save after it, which the compact stack pops as a fresh
// completion. Hence the callers replay everything.
//
// Safety:
//   - Stats (HIGHEST): hermes_apply_stat_event only accepts new_value > progress.
//   - Stats (CUMULATIVE): hermes_apply_stat_event_cumulative skips delta<0.
//   - Advancements: the game files win. An advancement event is only replayed when its
//     Hermes timestamp is newer than the player's advancement-file mtime (hermes_process_
//     decrypted_line's suppress_adv). So once Minecraft writes the file, a revoke (entry set
//     to not-done, or removed entirely) stays revoked; only gains newer than that write,
//     i.e. genuine not-yet-autosaved progress, are restored.
//   - Manual completions: is_manually_completed gates the done-flip in
//     hermes_apply_stat_event, so manual state is preserved.
void tracker_hermes_replay_window(Tracker *t, const AppSettings *settings,
                                  long long window_ms) {
    if (!t || !settings) return;
    if (!settings_hermes_enabled(settings) || !t->hermes_active) return;
    if (t->hermes_file_offset <= 0) return;

    FILE *play_log = hermes_open_log(t);
    if (!play_log) return;

    long saved_offset = t->hermes_file_offset;

    struct ReplayEntry {
        std::string line;
        long long time_ms;
    };
    std::vector<ReplayEntry> entries;
    long long max_time = 0;

    while (true) {
        long pos = ftell(play_log);
        if (pos < 0 || pos >= saved_offset) break;

        std::string line_buf;
        char chunk[8192];
        bool newline_found = false;
        while (fgets(chunk, sizeof(chunk), play_log)) {
            line_buf += chunk;
            if (!line_buf.empty() && line_buf.back() == '\n') {
                newline_found = true;
                break;
            }
            if (ftell(play_log) >= saved_offset) break;
        }
        if (!newline_found && line_buf.empty()) break;

        while (!line_buf.empty() && (line_buf.back() == '\n' || line_buf.back() == '\r'))
            line_buf.pop_back();
        if (line_buf.empty()) continue;

        std::string decrypted = t->hermes_rotator.processLine(line_buf);
        cJSON *peek = cJSON_ParseWithLength(decrypted.c_str(), decrypted.size());
        if (!peek) continue;

        cJSON *type_json = cJSON_GetObjectItem(peek, "type");
        cJSON *time_json = cJSON_GetObjectItem(peek, "time");
        bool keep = cJSON_IsString(type_json) && cJSON_IsNumber(time_json) &&
                    (strcmp(type_json->valuestring, "stat") == 0 ||
                     strcmp(type_json->valuestring, "advancement") == 0);
        if (keep) {
            long long tm = (long long) time_json->valuedouble;
            if (tm > max_time) max_time = tm;
            ReplayEntry e;
            e.line = std::move(decrypted);
            e.time_ms = tm;
            entries.push_back(std::move(e));
        }
        cJSON_Delete(peek);
    }

    // Forward-polling resumes from hermes_file_offset, which this pass never moved.
    fclose(play_log);

    if (entries.empty() || max_time == 0) return;
    long long cutoff = max_time - window_ms;

    char *workbuf = nullptr;
    const size_t workbuf_size = 4 * 1024 * 1024;
    bool any_changed = false;
    bool snapshots_changed = false;
    size_t applied = 0;

    for (auto &e: entries) {
        if (window_ms > 0 && e.time_ms < cutoff) continue;
        // disk_authoritative = true: this replay runs right after a full disk rebuild, so the
        // game files win. Advancements the disk records are not re-completed by replayed events.
        if (hermes_process_decrypted_line(t, settings, e.line,
                                          &workbuf, workbuf_size, &snapshots_changed,
                                          /*disk_authoritative=*/true)) {
            any_changed = true;
        }
        applied++;
    }

    if (workbuf) free(workbuf);

    if (window_ms > 0) {
        log_message(LOG_INFO,
                    "[TRACKER - HERMES] Replay window: scanned %zu event(s), applied %zu within %lldms "
                    "(cutoff=%lld, newest=%lld).\n",
                    entries.size(), applied, window_ms, cutoff, max_time);
    } else {
        log_message(LOG_INFO,
                    "[TRACKER - HERMES] Replay window: scanned %zu event(s), applied all %zu "
                    "(no cutoff, newest=%lld).\n",
                    entries.size(), applied, max_time);
    }

    if (any_changed) {
        if (!snapshots_changed) {
            tracker_recalculate_progress(t, settings);
        }
        t->hermes_wants_ipc_flush = true;
        if (snapshots_changed) {
            SDL_SetAtomicInt(&g_coop_broadcast_needed, 1);
        }
    }
}

// =============================================================================
//  END OF HERMES MOD LIVE-UPDATE SUPPORT FUNCTIONS
// =============================================================================


// Applies positions from a separate manual-layout file over the parsed template data.
// When a layout file is present it is authoritative: every goal's positions are reset and
// then re-read from the layout file (so any leftover inline positions are ignored). Goals
// absent from the layout file fall back to auto-layout. Keys mirror the language-file scheme
// so the same key is used everywhere (only advancement roots have ':' and '/' folded to '.').
static void tracker_apply_layout_overlay(TemplateData *td, cJSON *layout_json) {
    if (!td || !layout_json) return;

    auto apply = [&](const char *key, ManualPos *icon, ManualPos *text, ManualPos *progress) {
        cJSON *entry = cJSON_GetObjectItem(layout_json, key);
        parse_manual_pos(entry, "icon_pos", icon);
        parse_manual_pos(entry, "text_pos", text);
        if (progress) parse_manual_pos(entry, "progress_pos", progress);
    };

    // Advancements (and their criteria)
    for (int i = 0; i < td->advancement_count; i++) {
        TrackableCategory *cat = td->advancements ? td->advancements[i] : nullptr;
        if (!cat) continue;
        char cat_key[256];
        snprintf(cat_key, sizeof(cat_key), "advancement.%s", cat->root_name);
        for (char *p = cat_key; *p; p++) if (*p == ':' || *p == '/') *p = '.';
        apply(cat_key, &cat->icon_pos, &cat->text_pos, &cat->progress_pos);
        for (int c = 0; c < cat->criteria_count; c++) {
            TrackableItem *crit = cat->criteria ? cat->criteria[c] : nullptr;
            if (!crit) continue;
            char crit_key[512];
            snprintf(crit_key, sizeof(crit_key), "%s.criteria.%s", cat_key, crit->root_name);
            apply(crit_key, &crit->icon_pos, &crit->text_pos, &crit->progress_pos);
        }
    }

    // Stats (and their sub-stats)
    for (int i = 0; i < td->stat_count; i++) {
        TrackableCategory *cat = td->stats ? td->stats[i] : nullptr;
        if (!cat) continue;
        char cat_key[256];
        snprintf(cat_key, sizeof(cat_key), "stat.%s", cat->root_name);
        apply(cat_key, &cat->icon_pos, &cat->text_pos, &cat->progress_pos);
        for (int c = 0; c < cat->criteria_count; c++) {
            TrackableItem *crit = cat->criteria ? cat->criteria[c] : nullptr;
            if (!crit) continue;
            char crit_key[512];
            snprintf(crit_key, sizeof(crit_key), "%s.criteria.%s", cat_key, crit->root_name);
            apply(crit_key, &crit->icon_pos, &crit->text_pos, &crit->progress_pos);
        }
    }

    // Unlocks
    for (int i = 0; i < td->unlock_count; i++) {
        TrackableItem *item = td->unlocks ? td->unlocks[i] : nullptr;
        if (!item) continue;
        char key[256];
        snprintf(key, sizeof(key), "unlock.%s", item->root_name);
        apply(key, &item->icon_pos, &item->text_pos, &item->progress_pos);
    }

    // Custom goals
    for (int i = 0; i < td->custom_goal_count; i++) {
        TrackableItem *item = td->custom_goals ? td->custom_goals[i] : nullptr;
        if (!item) continue;
        char key[256];
        snprintf(key, sizeof(key), "custom.%s", item->root_name);
        apply(key, &item->icon_pos, &item->text_pos, &item->progress_pos);
    }

    // Multi-stage goals (the goal itself; stages have no manual position)
    for (int i = 0; i < td->multi_stage_goal_count; i++) {
        MultiStageGoal *goal = td->multi_stage_goals ? td->multi_stage_goals[i] : nullptr;
        if (!goal) continue;
        char key[256];
        snprintf(key, sizeof(key), "multi_stage_goal.%s", goal->root_name);
        apply(key, &goal->icon_pos, &goal->text_pos, &goal->progress_pos);
    }

    // Counter goals
    for (int i = 0; i < td->counter_goal_count; i++) {
        CounterGoal *goal = td->counter_goals ? td->counter_goals[i] : nullptr;
        if (!goal) continue;
        char key[256];
        snprintf(key, sizeof(key), "counter.%s", goal->root_name);
        apply(key, &goal->icon_pos, &goal->text_pos, &goal->progress_pos);
    }
}

bool tracker_load_and_parse_data(Tracker *t, AppSettings *settings) {
    // The template editor's unsaved copy wins over the files while the Visual Layout Editor is open.
    // Duplicated rather than consumed, because the override has to survive every reload until the
    // editor drops it, while everything parsed here is deleted at the end of this function.
    bool using_live_override = tracker_has_live_template_override();

    if (using_live_override) {
        log_message(LOG_INFO, "[TRACKER] Loading unsaved template preview from the template editor.\n");
    } else {
        log_message(LOG_INFO, "[TRACKER] Loading advancement template from: %s\n", t->advancement_template_path);
    }

    cJSON *template_json = using_live_override
                               ? cJSON_Duplicate(s_live_template_json, 1)
                               : cJSON_from_file(t->advancement_template_path);

    // A failed duplicate must not fall through into the "template file missing" recovery below,
    // which would reset the user's settings to the defaults over a preview that never loaded.
    if (using_live_override && !template_json) {
        log_message(LOG_ERROR, "[TRACKER] Could not copy the unsaved template preview. Using the file instead.\n");
        using_live_override = false;
        template_json = cJSON_from_file(t->advancement_template_path);
    }

    if (!template_json) {
        // --- TEMPLATE NOT FOUND & RECOVERY LOGIC ---
        log_message(LOG_ERROR, "[TRACKER] CRITICAL: Template file not found: %s\n", t->advancement_template_path);

        // 1. Temporarily disable 'Always On Top' to ensure the popup is visible
        bool was_on_top = (SDL_GetWindowFlags(t->window) & SDL_WINDOW_ALWAYS_ON_TOP);
        if (was_on_top) {
            SDL_SetWindowAlwaysOnTop(t->window, false);
        }

        // 2. Show a detailed error message
        char error_msg[MAX_PATH_LENGTH + 256];
        snprintf(error_msg, sizeof(error_msg),
                 "The selected template could not be found:\n%s\n\nAdvancely will now reset to the default template.",
                 t->advancement_template_path);
        show_error_message("Template Not Found", error_msg);

        // 3. Restore 'Always On Top' state after the user dismisses the popup
        if (was_on_top) {
            SDL_SetWindowAlwaysOnTop(t->window, true);
        }

        // 4. Reset the settings in memory to the application defaults
        strncpy(settings->version_str, DEFAULT_VERSION, sizeof(settings->version_str) - 1);
        settings->version_str[sizeof(settings->version_str) - 1] = '\0';

        strncpy(settings->category, DEFAULT_CATEGORY, sizeof(settings->category) - 1);
        settings->category[sizeof(settings->category) - 1] = '\0';

        strncpy(settings->optional_flag, DEFAULT_OPTIONAL_FLAG, sizeof(settings->optional_flag) - 1);
        settings->optional_flag[sizeof(settings->optional_flag) - 1] = '\0';
        settings->lang_flag[0] = '\0';

        // 5. Save these new default settings back to the settings.json file
        settings_save(settings, nullptr, SAVE_CONTEXT_ALL);

        // 6. Attempt to reload the data with the new default paths immediately
        construct_template_paths(settings);
        strncpy(t->advancement_template_path, settings->template_path, MAX_PATH_LENGTH - 1);
        t->advancement_template_path[MAX_PATH_LENGTH - 1] = '\0';

        strncpy(t->lang_path, settings->lang_path, MAX_PATH_LENGTH - 1);
        t->lang_path[MAX_PATH_LENGTH - 1] = '\0';

        strncpy(t->layout_path, settings->layout_path, MAX_PATH_LENGTH - 1);
        t->layout_path[MAX_PATH_LENGTH - 1] = '\0';

        strncpy(t->notes_path, settings->notes_path, MAX_PATH_LENGTH - 1);
        t->notes_path[MAX_PATH_LENGTH - 1] = '\0';

        template_json = cJSON_from_file(t->advancement_template_path);
        if (!template_json) {
            // If it fails even with the default, something is critically wrong.
            // Temporarily disable 'Always On Top' to ensure the popup is visible
            if (was_on_top) {
                SDL_SetWindowAlwaysOnTop(t->window, false);
            }
            show_error_message("Critical Error",
                               "The default template is missing or corrupted. Please reinstall Advancely.");

            // 3. Restore 'Always On Top' state after the user dismisses the popup
            if (was_on_top) {
                SDL_SetWindowAlwaysOnTop(t->window, true);
            }

            return false; // This is a fatal error
        }
    }

    // Declare lang_json as a local variable, this prevents memory leaks
    cJSON *lang_json = using_live_override
                           ? (s_live_lang_json ? cJSON_Duplicate(s_live_lang_json, 1) : nullptr)
                           : cJSON_from_file(t->lang_path);
    if (!lang_json) {
        // Handle case where lang file might still be missing for some reason
        lang_json = cJSON_CreateObject();
    }

    // Optional separate manual-layout file. When present it is authoritative for positions
    // and decorations; when absent, positions/decorations fall back to the template (inline),
    // preserving backwards compatibility. NULL simply means "no layout file".
    cJSON *layout_json = using_live_override
                             ? (s_live_layout_json ? cJSON_Duplicate(s_live_layout_json, 1) : nullptr)
                             : cJSON_from_file(t->layout_path);

    // Load settings.json to check for custom progress
    cJSON *settings_json = cJSON_from_file(get_settings_file_path());
    if (!settings_json) {
        log_message(LOG_ERROR, "[TRACKER] Failed to load or parse settings file.\n");
        return false;
    }

    // Parse the main categories from the template
    cJSON *advancements_json = cJSON_GetObjectItem(template_json, "advancements");
    cJSON *stats_json = cJSON_GetObjectItem(template_json, "stats");
    cJSON *unlocks_json = cJSON_GetObjectItem(template_json, "unlocks");
    cJSON *custom_json = cJSON_GetObjectItem(template_json, "custom"); // Custom goals, manually checked of by user
    cJSON *multi_stage_goals_json = cJSON_GetObjectItem(template_json, "multi_stage_goals");
    cJSON *counter_goals_json = cJSON_GetObjectItem(template_json, "counter_goals");
    // Decorations come from the layout file when one is present (authoritative); otherwise
    // from the template itself. Decoration display text always stays in the language file.
    cJSON *decorations_json = layout_json
                                  ? cJSON_GetObjectItem(layout_json, "decorations")
                                  : cJSON_GetObjectItem(template_json, "decorations");


    MC_Version version = settings_get_version_from_string(settings->version_str);

    // Parse the main categories
    // False as it's for advancements
    tracker_parse_categories(t, advancements_json, lang_json, &t->template_data->advancements,
                             &t->template_data->advancement_count, &t->template_data->total_criteria_count,
                             "advancement.", false, version, settings);

    // After parsing, calculate the count of actual advancements (excluding recipes)
    t->template_data->advancement_goal_count = 0;
    if (t->template_data->advancements) {
        for (int i = 0; i < t->template_data->advancement_count; i++) {
            // When it's NOT a recipe
            // Recipes count towards percentage progress
            if (t->template_data->advancements[i] && !t->template_data->advancements[i]->is_recipe) {
                t->template_data->advancement_goal_count++;
            }
        }
    }

    // True as it's for stats
    tracker_parse_categories(t, stats_json, lang_json, &t->template_data->stats,
                             &t->template_data->stat_count, &t->template_data->stat_total_criteria_count, "stat.",
                             true, version, settings);

    // Parse "unlock." prefix for unlocks
    tracker_parse_simple_trackables(t, unlocks_json, lang_json, &t->template_data->unlocks,
                                    &t->template_data->unlock_count, "unlock.", settings, false);

    // Parse "custom." prefix for custom goals
    tracker_parse_simple_trackables(t, custom_json, lang_json, &t->template_data->custom_goals,
                                    &t->template_data->custom_goal_count, "custom.", settings, true);

    tracker_parse_multi_stage_goals(t, multi_stage_goals_json, lang_json,
                                    &t->template_data->multi_stage_goals,
                                    &t->template_data->multi_stage_goal_count, settings);

    tracker_parse_counter_goals(t, counter_goals_json, lang_json,
                                &t->template_data->counter_goals,
                                &t->template_data->counter_goal_count, settings);

    tracker_parse_decorations(decorations_json, lang_json,
                              &t->template_data->decorations,
                              &t->template_data->decoration_count);

    // When a separate layout file is present, override the (inline) positions parsed above
    // with the layout file's positions. Authoritative: goals absent from the file reset to auto.
    if (layout_json) {
        tracker_apply_layout_overlay(t->template_data, layout_json);
    }


    // The map's hover tooltips read from here. Built after parsing so goals dropped from the
    // template take their descriptions with them, and from the same lang_json the display names
    // came from, so the editor's unsaved preview carries its descriptions too.
    tracker_build_goal_descriptions(t->template_data, lang_json);
    tracker_build_overlay_names(t->template_data, lang_json);

    // The template's run completion rule and the counter label that goes with it. The label comes
    // from the lang file so it translates; without one it is derived from the checked types.
    run_completion_parse(template_json, &t->template_data->run_completion);
    tracker_read_completion_label(t->template_data, lang_json);

    // An untouched Compact panel follows the template: its stock entry becomes the progress text
    // counter when the template has a custom, labelled run completion rule. Persisted right away,
    // since the overlay process reads its settings from the file.
    // The same for an untouched pop-out stack: every complex advancement of the template is selected.
    bool compact_defaults_changed = settings_default_compact_progress_text(settings, t->template_data);
    if (settings_default_compact_stack_complex(settings, t->template_data)) compact_defaults_changed = true;
    if (compact_defaults_changed)
        settings_save(settings, t->template_data, SAVE_CONTEXT_ALL);

    // Detect and flag criteria that are shared between multiple advancements
    tracker_detect_shared_icons(t, settings);

    // Automatically synchronize settings.json with the newly loaded template
    cJSON *settings_root = cJSON_from_file(get_settings_file_path());
    if (!settings_root) settings_root = cJSON_CreateObject();

    bool save_needed = false; // FLAG: Only write to disk if data ACTUALLY changed

    // Sync custom_progress — per-UUID schema. Iterate each player's subtree and
    // sync their goal entries against the current template. Preserve existing
    // values; insert defaults for newly added goals. Legacy-flat input (primitive
    // children under "custom_progress") is migrated under the host's UUID.
    {
        cJSON *old_custom_progress = cJSON_GetObjectItem(settings_root, "custom_progress");
        cJSON *new_custom_progress = cJSON_CreateObject();
        const char *host_uuid = settings->local_player.uuid;

        bool old_is_flat = false;
        if (old_custom_progress) {
            for (cJSON *c = old_custom_progress->child; c; c = c->next) {
                if (!cJSON_IsObject(c)) {
                    old_is_flat = true;
                    break;
                }
            }
        }

        auto build_uuid_subtree = [&](cJSON *old_subtree) {
            cJSON *new_sub = cJSON_CreateObject();
            for (int i = 0; i < t->template_data->custom_goal_count; i++) {
                TrackableItem *item = t->template_data->custom_goals[i];
                cJSON *old_item = old_subtree ? cJSON_GetObjectItem(old_subtree, item->root_name) : nullptr;
                if (old_item) {
                    cJSON_AddItemToObject(new_sub, item->root_name, cJSON_Duplicate(old_item, 1));
                } else if (item->goal > 0 || item->goal == -1) {
                    cJSON_AddNumberToObject(new_sub, item->root_name, 0);
                } else {
                    cJSON_AddBoolToObject(new_sub, item->root_name, false);
                }
            }
            return new_sub;
        };

        if (old_is_flat && host_uuid && host_uuid[0]) {
            // Wrap legacy flat values under host UUID.
            cJSON_AddItemToObject(new_custom_progress, host_uuid, build_uuid_subtree(old_custom_progress));
        } else if (old_custom_progress) {
            for (cJSON *uuid_sub = old_custom_progress->child; uuid_sub; uuid_sub = uuid_sub->next) {
                if (!cJSON_IsObject(uuid_sub) || !uuid_sub->string) continue;
                cJSON_AddItemToObject(new_custom_progress, uuid_sub->string, build_uuid_subtree(uuid_sub));
            }
        }
        // Ensure host's own subtree exists so the app has a place to write its own progress.
        if (host_uuid && host_uuid[0] && !cJSON_GetObjectItem(new_custom_progress, host_uuid)) {
            cJSON_AddItemToObject(new_custom_progress, host_uuid, build_uuid_subtree(nullptr));
        }

        if (json_objects_differ(old_custom_progress, new_custom_progress)) {
            cJSON_ReplaceItemInObject(settings_root, "custom_progress", new_custom_progress);
            save_needed = true;
        } else {
            cJSON_Delete(new_custom_progress);
        }
    }

    // Sync stat_progress_override — per-UUID schema. Unlike custom_progress (which materializes a
    // default entry per goal so counters have a place to store numeric progress), stat overrides are
    // pure manual-completion booleans where a missing key reads as false on every path. So we only
    // carry forward the existing `true` entries: stats dropped from the template fall away, and a
    // 650-stat template no longer writes 650 `false` rows every time it reloads. Single-criterion
    // stats share the parent key (their `.criteria.` key is never read), so only multi-criterion
    // stats get per-sub-stat keys.
    {
        cJSON *old_stat_override = cJSON_GetObjectItem(settings_root, "stat_progress_override");
        cJSON *new_stat_override = cJSON_CreateObject();
        const char *host_uuid = settings->local_player.uuid;

        bool old_is_flat = false;
        if (old_stat_override) {
            for (cJSON *c = old_stat_override->child; c; c = c->next) {
                if (!cJSON_IsObject(c)) {
                    old_is_flat = true;
                    break;
                }
            }
        }

        auto build_uuid_subtree = [&](cJSON *old_subtree) {
            cJSON *new_sub = cJSON_CreateObject();
            for (int i = 0; i < t->template_data->stat_count; i++) {
                TrackableCategory *stat_cat = t->template_data->stats[i];
                cJSON *old_cat_item = old_subtree ? cJSON_GetObjectItem(old_subtree, stat_cat->root_name) : nullptr;
                if (old_cat_item && cJSON_IsTrue(old_cat_item)) {
                    cJSON_AddItemToObject(new_sub, stat_cat->root_name, cJSON_Duplicate(old_cat_item, 1));
                }
                if (stat_cat->criteria_count > 1) {
                    for (int j = 0; j < stat_cat->criteria_count; j++) {
                        TrackableItem *sub_stat = stat_cat->criteria[j];
                        char sub_stat_key[512];
                        snprintf(sub_stat_key, sizeof(sub_stat_key), "%s.criteria.%s",
                                 stat_cat->root_name, sub_stat->root_name);
                        cJSON *old_sub_item = old_subtree ? cJSON_GetObjectItem(old_subtree, sub_stat_key) : nullptr;
                        if (old_sub_item && cJSON_IsTrue(old_sub_item)) {
                            cJSON_AddItemToObject(new_sub, sub_stat_key, cJSON_Duplicate(old_sub_item, 1));
                        }
                    }
                }
            }
            return new_sub;
        };

        if (old_is_flat && host_uuid && host_uuid[0]) {
            cJSON_AddItemToObject(new_stat_override, host_uuid, build_uuid_subtree(old_stat_override));
        } else if (old_stat_override) {
            for (cJSON *uuid_sub = old_stat_override->child; uuid_sub; uuid_sub = uuid_sub->next) {
                if (!cJSON_IsObject(uuid_sub) || !uuid_sub->string) continue;
                cJSON_AddItemToObject(new_stat_override, uuid_sub->string, build_uuid_subtree(uuid_sub));
            }
        }
        if (host_uuid && host_uuid[0] && !cJSON_GetObjectItem(new_stat_override, host_uuid)) {
            cJSON_AddItemToObject(new_stat_override, host_uuid, build_uuid_subtree(nullptr));
        }

        if (json_objects_differ(old_stat_override, new_stat_override)) {
            cJSON_ReplaceItemInObject(settings_root, "stat_progress_override", new_stat_override);
            save_needed = true;
        } else {
            cJSON_Delete(new_stat_override);
        }
    }

    // Sync hotkeys, matching by target_goal (root_name). The on-disk array is
    // sparse (only counters with bindings are saved), so index-based matching
    // would scramble bindings when users assign hotkeys to non-leading counters.
    cJSON *old_hotkeys_array = cJSON_GetObjectItem(settings_root, "hotkeys");
    cJSON *new_hotkeys_array = cJSON_CreateArray();

    for (int i = 0; i < t->template_data->custom_goal_count; i++) {
        TrackableItem *item = t->template_data->custom_goals[i];
        if (!item) continue;

        // Counters (target above 0 or infinite) own the increment/decrement pair and always get a
        // row. Plain custom goals (target 0) own the toggle, and there can be far more of those
        // than MAX_HOTKEYS, so they only get a row once they actually carry a binding.
        bool is_counter = (item->goal > 0 || item->goal == -1);
        cJSON *old_binding = nullptr;
        if (cJSON_IsArray(old_hotkeys_array)) {
            cJSON *old_hotkey_item = nullptr;
            cJSON_ArrayForEach(old_hotkey_item, old_hotkeys_array) {
                cJSON *old_target = cJSON_GetObjectItem(old_hotkey_item, "target_goal");
                if (cJSON_IsString(old_target) && old_target->valuestring &&
                    strcmp(old_target->valuestring, item->root_name) == 0) {
                    old_binding = old_hotkey_item;
                    break;
                }
            }
        }

        bool toggle_row_wanted = false;
        if (!is_counter && old_binding) {
            cJSON *old_tog_key = cJSON_GetObjectItem(old_binding, "toggle_key");
            cJSON *old_is_global = cJSON_GetObjectItem(old_binding, "is_global");
            bool tog_bound = cJSON_IsString(old_tog_key) && old_tog_key->valuestring &&
                             strcmp(old_tog_key->valuestring, "None") != 0 &&
                             old_tog_key->valuestring[0] != '\0';
            toggle_row_wanted = tog_bound || (cJSON_IsBool(old_is_global) && cJSON_IsTrue(old_is_global));
        }

        if (is_counter || toggle_row_wanted) {
            cJSON *new_hotkey_obj = cJSON_CreateObject();
            cJSON_AddStringToObject(new_hotkey_obj, "target_goal", item->root_name);

            const char *inc_key = "None";
            const char *dec_key = "None";
            const char *tog_key = "None";
            int inc_mods = HOTKEY_MOD_NONE;
            int dec_mods = HOTKEY_MOD_NONE;
            int tog_mods = HOTKEY_MOD_NONE;
            bool is_global = false;

            if (old_binding) {
                cJSON *old_inc_key = cJSON_GetObjectItem(old_binding, "increment_key");
                cJSON *old_dec_key = cJSON_GetObjectItem(old_binding, "decrement_key");
                cJSON *old_tog_key = cJSON_GetObjectItem(old_binding, "toggle_key");
                if (cJSON_IsString(old_inc_key) && old_inc_key->valuestring) inc_key = old_inc_key->valuestring;
                if (cJSON_IsString(old_dec_key) && old_dec_key->valuestring) dec_key = old_dec_key->valuestring;
                if (cJSON_IsString(old_tog_key) && old_tog_key->valuestring) tog_key = old_tog_key->valuestring;

                // Carry the modifier/global fields across too, or this rebuild would
                // silently downgrade every global binding back to focus-only.
                cJSON *old_inc_mods = cJSON_GetObjectItem(old_binding, "increment_mods");
                cJSON *old_dec_mods = cJSON_GetObjectItem(old_binding, "decrement_mods");
                cJSON *old_tog_mods = cJSON_GetObjectItem(old_binding, "toggle_mods");
                cJSON *old_is_global = cJSON_GetObjectItem(old_binding, "is_global");
                if (cJSON_IsNumber(old_inc_mods)) inc_mods = old_inc_mods->valueint;
                if (cJSON_IsNumber(old_dec_mods)) dec_mods = old_dec_mods->valueint;
                if (cJSON_IsNumber(old_tog_mods)) tog_mods = old_tog_mods->valueint;
                if (cJSON_IsBool(old_is_global)) is_global = cJSON_IsTrue(old_is_global);
            }

            cJSON_AddStringToObject(new_hotkey_obj, "increment_key", inc_key);
            cJSON_AddStringToObject(new_hotkey_obj, "decrement_key", dec_key);
            cJSON_AddStringToObject(new_hotkey_obj, "toggle_key", tog_key);
            cJSON_AddNumberToObject(new_hotkey_obj, "increment_mods", inc_mods);
            cJSON_AddNumberToObject(new_hotkey_obj, "decrement_mods", dec_mods);
            cJSON_AddNumberToObject(new_hotkey_obj, "toggle_mods", tog_mods);
            cJSON_AddBoolToObject(new_hotkey_obj, "is_global", is_global);
            cJSON_AddItemToArray(new_hotkeys_array, new_hotkey_obj);
        }
    }

    // Compare before replacing
    if (json_objects_differ(old_hotkeys_array, new_hotkeys_array)) {
        cJSON_ReplaceItemInObject(settings_root, "hotkeys", new_hotkeys_array);
        save_needed = true;
    } else {
        cJSON_Delete(new_hotkeys_array);
    }

    // An unsaved preview must not reach settings.json: goals that only exist in the editor would
    // leave orphaned custom_progress and hotkey entries behind the moment the user reverts.
    if (save_needed && using_live_override) {
        log_message(LOG_INFO, "[TRACKER] Unsaved template preview: skipping the settings.json sync.\n");
    } else if (save_needed) {
        log_message(LOG_INFO, "[TRACKER] Updating settings.json with new template data...\n");
        // This write is app-initiated, so the settings watcher has to swallow the dmon event it
        // causes. Clearing g_settings_changed after the write cannot do that: dmon delivers on its
        // own thread ~100ms later, long after the clear, which is what turned this into a reinit loop.
        SDL_SetAtomicInt(&g_suppress_settings_watch, 1);
        // Atomically write the synchronized settings back to the file.
        if (!cJSON_write_to_file_atomic(get_settings_file_path(), settings_root)) {
            log_message(LOG_ERROR, "[TRACKER] Failed to write synchronized settings.json.\n");
        }
    } else {
        // TODO: Debug
        log_message(LOG_INFO, "[TRACKER] Settings.json is up to date. Skipping write.\n");
    }
    cJSON_Delete(settings_root);

    // Legacy baselines are loaded lazily per-player in tracker_update /
    // tracker_update_coop_merged. Nothing to preload here.

    cJSON_Delete(template_json);
    if (lang_json) {
        cJSON_Delete(lang_json);
    }
    if (layout_json) {
        cJSON_Delete(layout_json);
    }

    // After parsing everything, determine the correct notes path and do an initial load.
    tracker_update_notes_path(t, settings);
    tracker_load_notes(t, settings);

    // Prime the 'last_known_world_name' with the initial world on first load.
    strncpy(t->template_data->last_known_world_name, t->world_name,
            sizeof(t->template_data->last_known_world_name) - 1);
    t->template_data->last_known_world_name[sizeof(t->template_data->last_known_world_name) - 1] = '\0';

    log_message(LOG_INFO, "[TRACKER] Initial template parsing complete.\n");

    return true; // Success
    // No need to delete settings_json, because it's not parsed, handled in tracker_update()
}


void tracker_free(Tracker **tracker, AppSettings *settings) {
    if (tracker && *tracker) {
        Tracker *t = *tracker;

        tracker_clear_live_template_override();

        // Save view state to settings and write to disk before destroying data
        if (settings) {
            settings->view_pan_x = t->camera_offset.x;
            settings->view_pan_y = t->camera_offset.y;
            settings->view_zoom = t->zoom_level;
            settings->view_locked = t->layout_locked;
            settings->view_camera_locked = t->camera_locked;
            settings->view_sweep_enabled = t->sweep_enabled;
            settings->view_locked_width = t->locked_layout_width;

            // Save settings immediately
            settings_save(settings, t->template_data, SAVE_CONTEXT_ALL);
        }

        // Free all textures in the cache
        if (t->texture_cache) {
            for (int i = 0; i < t->texture_cache_count; i++) {
                if (t->texture_cache[i].texture) {
                    SDL_DestroyTexture(t->texture_cache[i].texture);
                }
            }
            free(t->texture_cache);
            t->texture_cache = nullptr;
        }

        // Free all animations in the cache
        if (t->anim_cache) {
            for (int i = 0; i < t->anim_cache_count; i++) {
                if (t->anim_cache[i].anim) {
                    // THE ONLY PLACE WHERE ANIMATIONS ARE FREED
                    free_animated_texture(t->anim_cache[i].anim);
                }
            }
            free(t->anim_cache);
            t->anim_cache = nullptr;
        }

        if (t->minecraft_font) {
            TTF_CloseFont(t->minecraft_font);
        }

        if (t->template_data) {
            tracker_free_template_data(t->template_data);
            // This ONLY frees the CONTENT of the struct, not the struct itself
            free(t->template_data); // This frees the struct, STRUCT FREED HERE
            t->template_data = nullptr;
        }

        if (t->renderer) {
            SDL_DestroyRenderer(t->renderer);
            // We still have an address
            t->renderer = nullptr;
        }

        if (t->window) {
            SDL_DestroyWindow(t->window);
            // We still have an address
            t->window = nullptr;
        }

        // Forget the Hermes log (no handle is ever held on it)
        t->hermes_log_path[0] = '\0';
        t->hermes_active = false;
        t->hermes_world_name[0] = '\0';

        // Free Hermes coop stat cache
        if (t->hermes_coop_stat_cache) {
            delete static_cast<std::unordered_map<std::string, int> *>(t->hermes_coop_stat_cache);
            t->hermes_coop_stat_cache = nullptr;
        }
        delete static_cast<CalcPlayerStore *>(t->calc_player_store);
        t->calc_player_store = nullptr;
        delete static_cast<std::unordered_map<std::string, double> *>(t->hermes_live_stats);
        t->hermes_live_stats = nullptr;

        // Free Hermes per-player advancement-file mtime cache
        if (t->hermes_adv_mtime_by_uuid) {
            delete static_cast<std::unordered_map<std::string, uint64_t> *>(t->hermes_adv_mtime_by_uuid);
            t->hermes_adv_mtime_by_uuid = nullptr;
        }

        if (t->legacy_player_snapshots) {
            delete static_cast<std::unordered_map<std::string, PlayerLegacySnapshot> *>(t->legacy_player_snapshots);
            t->legacy_player_snapshots = nullptr;
        }

        if (t->stat_stage_baselines) {
            delete static_cast<std::unordered_map<std::string, StatStageBaseline> *>(t->stat_stage_baselines);
            t->stat_stage_baselines = nullptr;
        }

        // Free coop snapshot caches
        tracker_clear_coop_snapshot_cache(t);

        // tracker is heap allocated so free it
        free(t);
        t = nullptr;
        *tracker = nullptr;
        tracker = nullptr;
        log_message(LOG_INFO, "[TRACKER] Tracker freed!\n");
    }
}

bool tracker_build_coop_sync_label(const Tracker *t, const AppSettings *settings,
                                   char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (!t || !settings || !g_coop_ctx) return false;
    if (settings->network_mode != NETWORK_RECEIVER &&
        settings->network_mode != NETWORK_HOST)
        return false;
    CoopNetState net_state = coop_net_get_state(g_coop_ctx);
    if (net_state != COOP_NET_CONNECTED && net_state != COOP_NET_LISTENING) return false;

    int sel = t->selected_coop_player_idx;
    if (sel >= 0 && sel < settings->coop_player_count) {
        const CoopPlayer *p = &settings->coop_players[sel];
        const char *name = p->display_name[0] != '\0' ? p->display_name : p->username;
        snprintf(out, out_size, "Syncing for %s", name);
        return true;
    }

    int gsel = t->selected_coop_ghost_idx;
    if (gsel >= 0 && gsel < g_coop_ctx->ghost_player_count) {
        const CoopGhostPlayer *g = &g_coop_ctx->ghost_players[gsel];
        const char *name = g->display_name[0] != '\0' ? g->display_name : g->username;
        snprintf(out, out_size, "Syncing for %s", name);
        return true;
    }

    // Host viewing All Players: world name already names the host's world, so
    // a "Syncing with <Host>" label would be redundant. Receiver only past here.
    if (settings->network_mode != NETWORK_RECEIVER) return false;

    // All Players -> show host name
    CoopLobbyPlayer lobby[COOP_MAX_LOBBY];
    int lobby_count = coop_net_get_lobby_players(g_coop_ctx, lobby, COOP_MAX_LOBBY);
    const char *host_name = "Host";
    for (int i = 0; i < lobby_count; i++) {
        if (lobby[i].is_host) {
            host_name = lobby[i].display_name[0] != '\0' ? lobby[i].display_name : lobby[i].username;
            break;
        }
    }
    snprintf(out, out_size, "Syncing with %s", host_name);
    return true;
}

void tracker_update_title(Tracker *t, const AppSettings *settings) {
    if (!t || !t->template_data || !settings) return;

    char title_buffer[512];
    char formatted_time[64];
    char formatted_update_time[64];

    format_igt(t->template_data->play_time_ticks, t->template_data->speedrunigt_ms, formatted_time,
               sizeof(formatted_time), settings->igt_unit_spacing, settings->igt_always_show_ms);

    // Format the time since last update (snapped to 5s intervals like the overlay)
    float last_update_time_5_seconds = floorf(t->time_since_last_update / 5.0f) * 5.0f;
    format_time_since_update(last_update_time_5_seconds, formatted_update_time, sizeof(formatted_update_time),
                             settings->igt_unit_spacing);

    // The counter is the run completion set when the template has one, else Adv/Ach by version.
    MC_Version version = settings_get_version_from_string(settings->version_str);

    char progress_chunk[512] = "";
    const char *counter_label = "";
    int counter_done = 0, counter_total = 0;
    bool show_adv_counter = tracker_get_progress_counter(t->template_data, version, &counter_label,
                                                         &counter_done, &counter_total);
    bool show_prog_percent = tracker_progress_percent_shown(t->template_data);

    // OS window title uses 4 spaces around the configured separator.
    const char *title_sep_char = (settings->overlay_progress_separator[0] != '\0')
                                     ? settings->overlay_progress_separator
                                     : "|";
    char title_sep[24];
    snprintf(title_sep, sizeof(title_sep), "    %s    ", title_sep_char);

    if (show_adv_counter && show_prog_percent) {
        snprintf(progress_chunk, sizeof(progress_chunk), "%s%s: %d/%d    -    %s: %.2f%%",
                 title_sep, counter_label, counter_done, counter_total,
                 tracker_progress_percent_label(t->template_data, "Progress"),
                 t->template_data->overall_progress_percentage);
    } else if (show_adv_counter) {
        snprintf(progress_chunk, sizeof(progress_chunk), "%s%s: %d/%d",
                 title_sep, counter_label, counter_done, counter_total);
    } else if (show_prog_percent) {
        snprintf(progress_chunk, sizeof(progress_chunk), "%s%s: %.2f%%",
                 title_sep, tracker_progress_percent_label(t->template_data, "Progress"),
                 t->template_data->overall_progress_percentage);
    }

    char category_chunk[MAX_PATH_LENGTH + 10] = "";
    if (settings->category_display_name[0] != '\0') {
        snprintf(category_chunk, sizeof(category_chunk), "    -    %s", settings->category_display_name);
    }

    // For receivers, show co-op sync label instead of world name
    char world_display[MAX_PATH_LENGTH];
    if (!tracker_build_coop_sync_label(t, settings, world_display, sizeof(world_display))) {
        strncpy(world_display, t->world_name, sizeof(world_display) - 1);
        world_display[sizeof(world_display) - 1] = '\0';
    }

    snprintf(title_buffer, sizeof(title_buffer),
             "  %s  %s%s%s    -    %s%s%s%s%s IGT%s%s %s",
             TRACKER_TITLE, ADVANCELY_VERSION, title_sep, world_display,
             settings->display_version_str,
             category_chunk,
             progress_chunk, title_sep, formatted_time,
             title_sep,
             settings_hermes_enabled(settings) ? "Synced:" : "Upd:",
             formatted_update_time);

    SDL_SetWindowTitle(t->window, title_buffer);
}

void tracker_load_notes(Tracker *t, const AppSettings *settings) {
    (void) settings; // Settings parameter is no longer used for the path
    if (!t || t->notes_path[0] == '\0') {
        if (t) t->notes_buffer[0] = '\0';
        return;
    }

    FILE *file = fopen(t->notes_path, "r");
    if (!file) {
        // File doesn't exist, which is fine for a new world. Ensure buffer is empty.
        t->notes_buffer[0] = '\0';
        return;
    }

    // Read the entire file into the buffer
    size_t bytes_read = fread(t->notes_buffer, 1, sizeof(t->notes_buffer) - 1, file);
    t->notes_buffer[bytes_read] = '\0'; // Ensure null-termination
    fclose(file);
}

void tracker_save_notes(const Tracker *t, const AppSettings *settings) {
    (void) settings; // Settings parameter is no longer used for the path
    if (!t || t->notes_path[0] == '\0') {
        return;
    }

    FILE *file = fopen(t->notes_path, "w");
    if (file) {
        fputs(t->notes_buffer, file);
        fclose(file);
    } else {
        log_message(LOG_ERROR, "[TRACKER] Failed to open notes file for writing: %s\n", t->notes_path);
    }
}

void tracker_print_debug_status(Tracker *t, const AppSettings *settings) {
    if (!t || !t->template_data) return;

    cJSON *settings_json = cJSON_from_file(get_settings_file_path());
    cJSON *override_obj = get_per_uuid_progress_obj(settings_json, "stat_progress_override",
                                                    settings->local_player.uuid);

    // Also load the current game version used
    MC_Version version = settings_get_version_from_string(settings->version_str);

    // Use the latched completion flag (honors the optional completion thresholds).
    bool is_run_complete = t->template_data->run_completed;

    // Format the time to DD:HH:MM:SS.MS — use frozen time when the run is completed, unless
    // the timer is configured to keep counting up.
    char formatted_time[128];
    long long display_ticks = (is_run_complete && settings->igt_freeze_on_completion)
                                  ? t->template_data->frozen_play_time_ticks
                                  : t->template_data->play_time_ticks;
    format_igt(display_ticks, t->template_data->speedrunigt_ms, formatted_time, sizeof(formatted_time),
               settings->igt_unit_spacing, settings->igt_always_show_ms);


    log_message(LOG_INFO, "============================================================\n");
    // For receivers, show co-op sync label instead of world name
    char dbg_sync_buf[MAX_PATH_LENGTH];
    if (tracker_build_coop_sync_label(t, settings, dbg_sync_buf, sizeof(dbg_sync_buf))) {
        log_message(LOG_INFO, " World:      %s\n", dbg_sync_buf);
    } else {
        log_message(LOG_INFO, " World:      %s\n", t->world_name);
    }
    log_message(LOG_INFO, " Version:    %s\n", settings->display_version_str);

    // When category display name isn't empty
    if (settings->category_display_name[0] != '\0') {
        log_message(LOG_INFO, " Category:   %s\n", settings->category_display_name);
    }

    log_message(LOG_INFO, " Play Time:  %s\n", formatted_time);
    log_message(LOG_INFO, "============================================================\n");


    if (is_run_complete) {
        log_message(LOG_INFO, "\n                  *** RUN COMPLETED! ***\n\n");
        log_message(LOG_INFO, "                  Final Time: %s\n\n", formatted_time);
        log_message(LOG_INFO, "============================================================\n");
    } else {
        // Advancements or Achievements
        if (version >= MC_VERSION_1_12) {
            log_message(LOG_INFO, "[Advancements] %d / %d completed\n", t->template_data->advancements_completed_count,
                        t->template_data->advancement_goal_count); // Excluding recipes
        } else {
            log_message(LOG_INFO, "[Achievements] %d / %d completed\n", t->template_data->advancements_completed_count,
                        t->template_data->advancement_goal_count);
        }
        for (int i = 0; i < t->template_data->advancement_count; i++) {
            TrackableCategory *adv = t->template_data->advancements[i];

            const char *status_text;
            // For Legacy only show completed if earned in this session's snapshot
            if (version <= MC_VERSION_1_6_4) {
                bool earned_this_session = adv->done && !adv->done_in_snapshot;
                // status_text = earned_this_session ? "COMPLETED" : "INCOMPLETE";
                // To see pre-existing ones:
                status_text = earned_this_session ? "COMPLETED (New)" : (adv->done ? "COMPLETED (Old)" : "INCOMPLETE");
            } else {
                // For Modern, the 'done' flag is always correct within the local stats file
                status_text = adv->done ? "COMPLETED" : "INCOMPLETE";
            }

            // Only print criteria count if there are more than 1
            if (adv->criteria_count > 1) {
                log_message(LOG_INFO, "  - %s (%d/%d criteria): %s\n", adv->display_name, adv->completed_criteria_count,
                            adv->criteria_count,
                            status_text);
            } else {
                log_message(LOG_INFO, "  - %s: %s\n", adv->display_name, status_text);
            }


            for (int j = 0; j < adv->criteria_count; j++) {
                TrackableItem *crit = adv->criteria[j];
                // takes translation from the language file otherwise root_name
                // Print if criteria is shared
                log_message(LOG_INFO, "    - %s: %s%s\n", crit->display_name, crit->is_shared ? "SHARED - " : "",
                            crit->done ? "DONE" : "NOT DONE");
            }
        }

        // Other categories...

        // Now supporting stats with criteria
        for (int i = 0; i < t->template_data->stat_count; i++) {
            TrackableCategory *stat_cat = t->template_data->stats[i];

            // Hide a no-icon stat ONLY if the version is pre-1.7.2 (legacy)
            // With target value being 0 or NOT EXISTENT and legacy version it should act as hidden stat for multi-stage
            // It's a "tracker-only" stat with no goal, USED WITHIN MULTI-STAGE FOR LEGACY VERSIONS
            if (version < MC_VERSION_1_6_4 && stat_cat->icon_path[0] == '\0') continue;

            const char *status_text;
            cJSON *parent_override = override_obj ? cJSON_GetObjectItem(override_obj, stat_cat->root_name) : nullptr;
            if (stat_cat->done) {
                status_text = (stat_cat->is_manually_completed && cJSON_IsTrue(parent_override))
                                  ? "COMPLETED (MANUAL)"
                                  : "COMPLETED";
            } else {
                status_text = "INCOMPLETE";
            }

            // Check if this is a single-criterion stat
            if (stat_cat->criteria_count == 1) {
                // --- SINGLE-CRITERION PRINT FORMAT ---
                TrackableItem *sub_stat = stat_cat->criteria[0];

                // Status of the single criterion
                const char *sub_status_text;
                if (sub_stat->done) {
                    sub_status_text = (sub_stat->is_manually_completed && cJSON_IsTrue(parent_override))
                                          ? "DONE (MANUAL)"
                                          : "DONE";
                } else {
                    sub_status_text = "NOT DONE";
                }

                // Check if the single criterion has a target greater 0 or -1
                if (sub_stat->goal > 0) {
                    // It's a completable single-criterion stat
                    log_message(LOG_INFO, "[Stat] %s: %d / %d - %s\n",
                                stat_cat->display_name,
                                sub_stat->progress,
                                sub_stat->goal,
                                sub_status_text);
                } else if (sub_stat->goal == -1) {
                    // When target is -1 it acts as infinte counter, then goal doesn't get printed
                    // It's a completable single-criterion stat
                    log_message(LOG_INFO, "[Stat] %s: %d - %s\n",
                                stat_cat->display_name,
                                sub_stat->progress,
                                sub_status_text);
                } else if (sub_stat->goal == 0 && version <= MC_VERSION_1_6_4) {
                    // When target value would be 0 or NOT EXISTENT, but "icon" key exists, then "icon" key should be removed
                    // NO STAT SHOULD EVER HAVE A GOAL OF 0
                    // HERE WE'RE HANDLING GOAL OF 0 AND NO ICON KEY
                    // THEN it's a hidden stat for multi-stage for legacy
                    log_message(LOG_INFO, "[Stat Tracker] %s: %d\n",
                                stat_cat->display_name,
                                sub_stat->progress);
                } else {
                    // When target value is 0 or NOT EXISTENT for mid-era and modern versions
                    // Then it's a MISTAKE IN THE TEMPLATE FILE
                    log_message(
                        LOG_INFO,
                        "[Stat] %s: %d\n - HAS GOAL OF %d, which it shouldn't have. This stat can't be completed.\n",
                        stat_cat->display_name,
                        sub_stat->progress,
                        sub_stat->goal);
                }
            } else {
                // Full stat category uses the status of the category, others use sub_status above
                log_message(LOG_INFO, "[Stat Category] %s (%d/%d): %s\n",
                            stat_cat->display_name,
                            stat_cat->completed_criteria_count,
                            stat_cat->criteria_count,
                            status_text);

                // Print each sub-stat (criterion)
                for (int j = 0; j < stat_cat->criteria_count; j++) {
                    TrackableItem *sub_stat = stat_cat->criteria[j];
                    const char *sub_status_text;
                    char sub_stat_key[512];
                    snprintf(sub_stat_key, sizeof(sub_stat_key), "%s.criteria.%s", stat_cat->root_name,
                             sub_stat->root_name);
                    cJSON *sub_override = override_obj ? cJSON_GetObjectItem(override_obj, sub_stat_key) : nullptr;
                    if (sub_stat->done) {
                        sub_status_text = (sub_stat->is_manually_completed && cJSON_IsTrue(sub_override))
                                              ? "DONE (MANUAL)"
                                              : "DONE";
                    } else {
                        sub_status_text = "NOT DONE";
                    }
                    // You could add a check here for sub_stat->goal != -1 if you don't want to print progress for untracked stats
                    log_message(LOG_INFO, "  - %s: %s%d / %d - %s\n",
                                sub_stat->display_name,
                                sub_stat->is_shared ? "SHARED - " : "",
                                sub_stat->progress,
                                sub_stat->goal,
                                sub_status_text);
                }
            }
        }


        // Only print unlocks if they exist
        if (t->template_data->unlock_count > 0) {
            log_message(LOG_INFO, "[Unlocks] %d / %d completed\n", t->template_data->unlocks_completed_count,
                        t->template_data->unlock_count);
        }

        // Loop to print each unlock individually
        for (int i = 0; i < t->template_data->unlock_count; i++) {
            TrackableItem *unlock = t->template_data->unlocks[i];
            if (!unlock) continue;
            log_message(LOG_INFO, "  - %s: %s\n", unlock->display_name, unlock->done ? "UNLOCKED" : "LOCKED");
        }


        for (int i = 0; i < t->template_data->custom_goal_count; i++) {
            TrackableItem *custom_goal = t->template_data->custom_goals[i];

            // Check if the custom goal is a counter (has a target > 0)
            if (custom_goal->goal == -1) {
                // Case 1: Infinite counter. Show the count, or "COMPLETED" if overridden.
                if (custom_goal->done) {
                    log_message(LOG_INFO, "[Custom Counter] %s: COMPLETED (MANUAL)\n", custom_goal->display_name);
                } else {
                    log_message(LOG_INFO, "[Custom Counter] %s: %d\n", custom_goal->display_name,
                                custom_goal->progress);
                }
            } else if (custom_goal->goal > 0) {
                // Case 2: Normal counter with a target goal.
                log_message(LOG_INFO, "[Custom Counter] %s: %d / %d - %s\n",
                            custom_goal->display_name,
                            custom_goal->progress,
                            custom_goal->goal,
                            custom_goal->done ? "COMPLETED" : "INCOMPLETE");
            } else {
                // Case 3: Simple on/off toggle when goal == 0 or not set
                log_message(LOG_INFO, "[Custom Goal] %s: %s\n",
                            custom_goal->display_name,
                            custom_goal->done ? "COMPLETED" : "INCOMPLETE");
            }
        }

        for (int i = 0; i < t->template_data->multi_stage_goal_count; i++) {
            MultiStageGoal *goal = t->template_data->multi_stage_goals[i];
            if (goal && goal->stages && goal->current_stage < goal->stage_count) {
                SubGoal *active_stage = goal->stages[goal->current_stage];

                // A stat or mirror stage carries a value, the other types are text only
                char stage_suffix[48];
                ms_stage_progress_suffix(stage_suffix, sizeof(stage_suffix), active_stage);
                log_message(LOG_INFO, "[Multi-Stage Goal] %s: %s%s\n", goal->display_name,
                            ms_stage_shown_text(goal, goal->current_stage), stage_suffix);
            }
        }

        for (int i = 0; i < t->template_data->counter_goal_count; i++) {
            CounterGoal *counter = t->template_data->counter_goals[i];
            if (!counter) continue;
            log_message(LOG_INFO, "[Counter] %s: %d / %d - %s\n",
                        counter->display_name,
                        counter->completed_count,
                        counter->linked_goal_count,
                        counter->done ? "COMPLETED" : "INCOMPLETE");
        }

        // Print if advancements are more than zero or progress isn't empty
        if (t->template_data->advancement_goal_count > 0 &&
            !(t->template_data->run_completion.progress && t->template_data->completion_goal_count == 0)) {
            if (version >= MC_VERSION_1_12) {
                log_message(LOG_INFO, "[Advancements] %d / %d completed\n",
                            t->template_data->advancements_completed_count,
                            t->template_data->advancement_goal_count); // Excluding recipes
            } else {
                log_message(LOG_INFO, "[Achievements] %d / %d completed\n",
                            t->template_data->advancements_completed_count,
                            t->template_data->advancement_goal_count);
            }
        }

        // The template's run completion rule, when it requires a subset: the counter the tracker and
        // overlay show instead of the advancement counter, and the rule behind it.
        if (t->template_data->completion_goal_count > 0) {
            const RunCompletionRule *rule = &t->template_data->run_completion;
            const char *rc_label = "";
            int rc_done = 0, rc_total = 0;
            tracker_get_progress_counter(t->template_data, version, &rc_label, &rc_done, &rc_total);
            char rule_types[160] = "";
            for (int i = 0; i < RC_TYPE_COUNT; i++) {
                if (!rule->types[i]) continue;
                if (rule_types[0] != '\0') strncat(rule_types, ", ", sizeof(rule_types) - strlen(rule_types) - 1);
                strncat(rule_types, run_completion_type_key((RunCompletionType) i),
                        sizeof(rule_types) - strlen(rule_types) - 1);
            }
            if (rule->progress) {
                if (rule_types[0] != '\0') strncat(rule_types, ", ", sizeof(rule_types) - strlen(rule_types) - 1);
                strncat(rule_types, "progress", sizeof(rule_types) - strlen(rule_types) - 1);
            }
            log_message(LOG_INFO, "[Run Completion] %s: %d / %d completed (types: %s; individual goals: %d)\n",
                        rc_label, rc_done, rc_total, rule_types[0] != '\0' ? rule_types : "none",
                        rule->goal_ref_count);
        }
        if (t->template_data->run_completion.use_count) {
            log_message(LOG_INFO, "[Run Completion] Count target: %d\n", t->template_data->run_completion.count);
        }

        if (tracker_progress_percent_shown(t->template_data)) {
            log_message(LOG_INFO, "[Overall Progress] %.2f%%\n", t->template_data->overall_progress_percentage);
            if (t->template_data->run_completion.use_percent) {
                log_message(LOG_INFO, "[Run Completion] Percentage target: %.2f%% (%s)\n",
                            t->template_data->run_completion.percent,
                            t->template_data->run_completion.use_count
                                ? (t->template_data->run_completion.require_both ? "AND count" : "OR count")
                                : "alone");
            }
        }

        log_message(LOG_INFO, "============================================================\n");
    }
    // Force the output buffer to write to the console immediately
    fflush(stdout);
}
