// Replaces levels/menu/script.c: the file select (level_main_menu_entry_1) and the act selector
// (level_main_menu_entry_2). The original act selector jumps to "level_main_menu_entry_2 + 42",
// an offset that is only right for the N64 command list; the extra NO_SEGMENTED_MEMORY CALL
// shifts it and it lands mid-command. Here the skip goes to a script of its own instead.
// The Goddard segment is not loaded: nothing on these screens uses it.
#include <ultra64.h>
#include "sm64.h"
#include "behavior_data.h"
#include "model_ids.h"
#include "seq_ids.h"
#include "segment_symbols.h"
#include "level_commands.h"

#include "game/area.h"
#include "game/level_update.h"
#include "menu/file_select.h"
#include "menu/star_select.h"

#include "levels/scripts.h"

#include "actors/common1.h"

#include "make_const_nonconst.h"
#include "levels/menu/header.h"

s32 sat_title_leave_script(s16 arg, s32 reg); // sm64_title.c
void sat_level_bank(int level);              // sat_main.c

const LevelScript level_main_menu_entry_1[] = {
    // The title's overlay is done with: the cart is the native meshes' and the sounds' again
    CALL(/*arg*/ 0, /*func*/ sat_title_leave_script),
    INIT_LEVEL(),
    LOAD_MIO0(/*seg*/ 0x07, _menu_segment_7SegmentRomStart, _menu_segment_7SegmentRomEnd),
    LOAD_RAW (/*seg*/ 0x13, _behaviorSegmentRomStart, _behaviorSegmentRomEnd),
    ALLOC_LEVEL_POOL(),
    LOAD_MODEL_FROM_GEO(MODEL_MAIN_MENU_MARIO_SAVE_BUTTON,      geo_menu_mario_save_button),
    LOAD_MODEL_FROM_GEO(MODEL_MAIN_MENU_RED_ERASE_BUTTON,       geo_menu_erase_button),
    LOAD_MODEL_FROM_GEO(MODEL_MAIN_MENU_BLUE_COPY_BUTTON,       geo_menu_copy_button),
    LOAD_MODEL_FROM_GEO(MODEL_MAIN_MENU_YELLOW_FILE_BUTTON,     geo_menu_file_button),
    LOAD_MODEL_FROM_GEO(MODEL_MAIN_MENU_GREEN_SCORE_BUTTON,     geo_menu_score_button),
    LOAD_MODEL_FROM_GEO(MODEL_MAIN_MENU_MARIO_SAVE_BUTTON_FADE, geo_menu_mario_save_button_fade),
    LOAD_MODEL_FROM_GEO(MODEL_MAIN_MENU_MARIO_NEW_BUTTON,       geo_menu_mario_new_button),
    LOAD_MODEL_FROM_GEO(MODEL_MAIN_MENU_MARIO_NEW_BUTTON_FADE,  geo_menu_mario_new_button_fade),
    LOAD_MODEL_FROM_GEO(MODEL_MAIN_MENU_PURPLE_SOUND_BUTTON,    geo_menu_sound_button),
    LOAD_MODEL_FROM_GEO(MODEL_MAIN_MENU_GENERIC_BUTTON,         geo_menu_generic_button),

    AREA(/*index*/ 1, geo_menu_file_select_strings_and_menu_cursor),
        OBJECT(/*model*/ MODEL_NONE, /*pos*/ 0, 0, -19000, /*angle*/ 0, 0, 0, /*bhvParam*/ BPARAM1(0x04), /*bhv*/ bhvMenuButtonManager),
        OBJECT(/*model*/ MODEL_MAIN_MENU_YELLOW_FILE_BUTTON, /*pos*/ 0, 0, -19000, /*angle*/ 0, 0, 0, /*bhvParam*/ BPARAM1(0x04), /*bhv*/ bhvYellowBackgroundInMenu),
        TERRAIN(/*terrainData*/ main_menu_seg7_collision),
    END_AREA(),

    FREE_LEVEL_POOL(),
    LOAD_AREA(/*area*/ 1),
    SET_MENU_MUSIC(/*seq*/ SEQ_MENU_FILE_SELECT),
    TRANSITION(/*transType*/ WARP_TRANSITION_FADE_FROM_COLOR, /*time*/ 16, /*color*/ 0xFF, 0xFF, 0xFF),
    CALL(/*arg*/ 0, /*func*/ lvl_init_menu_values_and_cursor_pos),
    CALL_LOOP(/*arg*/ 0, /*func*/ lvl_update_obj_and_load_file_selected),
    GET_OR_SET(/*op*/ OP_SET, /*var*/ VAR_CURR_SAVE_FILE_NUM),
    STOP_MUSIC(/*fadeOutTime*/ 0x00BE),
    TRANSITION(/*transType*/ WARP_TRANSITION_FADE_INTO_COLOR, /*time*/ 16, /*color*/ 0xFF, 0xFF, 0xFF),
    SLEEP(/*frames*/ 16),
    CLEAR_LEVEL(),
    SLEEP_BEFORE_EXIT(/*frames*/ 1),
    SET_REG(/*value*/ LEVEL_CASTLE_GROUNDS),
    EXIT_AND_EXECUTE(/*seg*/ 0x15, _scriptsSegmentRomStart, _scriptsSegmentRomEnd, level_main_scripts_entry),
};

// Not a course (lvl_set_current_level returned 0): no act to choose
static const LevelScript sat_menu_no_act[] = {
    EXIT(),
};

s32 sat_menus_skipped(s16 arg, s32 reg); // sm64_entry.c
#include "game/save_file.h"

// Unattended builds: the act the selector would offer first, its star not collected yet
static s32 sat_choose_act(UNUSED s16 arg, UNUSED s32 reg) {
    const u8 flags = save_file_get_star_flags(gCurrSaveFileNum - 1, COURSE_NUM_TO_INDEX(gCurrCourseNum));
    s32 act;

    extern const unsigned int sat_bench_act; // sat_main.c: bench.sh ACT=<n>

    gCurrActNum = 1;
    if (sat_bench_act != 0) {
        gCurrActNum = sat_bench_act;
        return 0;
    }
    for (act = 0; act < 6; act++) {
        if (!(flags & (1 << act))) {
            gCurrActNum = act + 1;
            break;
        }
    }
    return 0;
}

static const LevelScript sat_menu_auto_act[] = {
    CALL(/*arg*/ 0, /*func*/ sat_choose_act),
    EXIT(),
};

// The level's bank (sat_main.c): read before anything of the level is
static s32 sat_level_bank_script(UNUSED s16 arg, s32 reg) {
    sat_level_bank(gCurrLevelNum);
    return reg;
}

const LevelScript level_main_menu_entry_2[] = {
    CALL(/*arg*/ 0, /*func*/ lvl_set_current_level),
    CALL(/*arg*/ 0, /*func*/ sat_level_bank_script),
    JUMP_IF(/*op*/ OP_EQ, /*arg*/ 0, sat_menu_no_act),
    CALL(/*arg*/ 0, /*func*/ sat_menus_skipped),
    JUMP_IF(/*op*/ OP_EQ, /*arg*/ 1, sat_menu_auto_act),
    INIT_LEVEL(),
    LOAD_MIO0(/*seg*/ 0x07, _menu_segment_7SegmentRomStart, _menu_segment_7SegmentRomEnd),
    ALLOC_LEVEL_POOL(),

    AREA(/*index*/ 2, geo_menu_act_selector_strings),
        OBJECT(/*model*/ MODEL_NONE, /*pos*/ 0, -100, 0, /*angle*/ 0, 0, 0, /*bhvParam*/ BPARAM1(0x04), /*bhv*/ bhvActSelector),
        TERRAIN(/*terrainData*/ main_menu_seg7_collision),
    END_AREA(),

    FREE_LEVEL_POOL(),
    LOAD_AREA(/*area*/ 2),
    // With NO_SEGMENTED_MEMORY sVisibleStars keeps its old value unless reset before the fade
    CALL(/*arg*/ 0, /*func*/ lvl_init_act_selector_values_and_stars),
    TRANSITION(/*transType*/ WARP_TRANSITION_FADE_FROM_COLOR, /*time*/ 16, /*color*/ 0xFF, 0xFF, 0xFF),
    SLEEP(/*frames*/ 16),
    SET_MENU_MUSIC(/*seq*/ 0x000D),
    CALL_LOOP(/*arg*/ 0, /*func*/ lvl_update_obj_and_load_act_button_actions),
    GET_OR_SET(/*op*/ OP_SET, /*var*/ VAR_CURR_ACT_NUM),
    STOP_MUSIC(/*fadeOutTime*/ 0x00BE),
    TRANSITION(/*transType*/ WARP_TRANSITION_FADE_INTO_COLOR, /*time*/ 16, /*color*/ 0xFF, 0xFF, 0xFF),
    SLEEP(/*frames*/ 16),
    CLEAR_LEVEL(),
    SLEEP_BEFORE_EXIT(/*frames*/ 1),
    EXIT(),
};
