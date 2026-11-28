// Replaces level_main_menu_entry_2 from levels/menu/script.c. The original jumps to
// "level_main_menu_entry_2 + 42", an offset that is only right for the N64 command sizes;
// with NO_SEGMENTED_MEMORY it lands mid-command and crashes. There is no act selector yet: a
// course starts at the act the selector would offer first, its first star not collected yet.
#include <ultra64.h>
#include "sm64.h"
#include "level_commands.h"
#include "game/level_update.h"
#include "game/area.h"
#include "game/save_file.h"

// needsAct: what lvl_set_current_level() returned (TRUE for a course)
static s32 sat_choose_act(UNUSED s16 arg, s32 needsAct) {
    if (needsAct) {
        const u8 flags = save_file_get_star_flags(gCurrSaveFileNum - 1, COURSE_NUM_TO_INDEX(gCurrCourseNum));
        s32 act;

        gCurrActNum = 1;
        for (act = 0; act < 6; act++) {
            if (!(flags & (1 << act))) {
                gCurrActNum = act + 1;
                break;
            }
        }
    }
    return needsAct;
}

#include "make_const_nonconst.h"

const LevelScript level_main_menu_entry_2[] = {
    CALL(/*arg*/ 0, /*func*/ lvl_set_current_level),
    CALL(/*arg*/ 0, /*func*/ sat_choose_act),
    EXIT(),
};
