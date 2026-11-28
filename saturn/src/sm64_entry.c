// Replaces levels/entry.c: the title screen (Goddard's Mario head) is skipped, the game starts
// at the file select. Unattended builds (AUTOPLAY=1) go straight into Castle Grounds.
#include <ultra64.h>
#include "sm64.h"
#include "segment_symbols.h"
#include "level_commands.h"
#include "level_table.h"

#include "levels/scripts.h"
#include "levels/menu/header.h"

#include "make_const_nonconst.h"

extern const unsigned int sat_skip_menus; // sat_main.c

s32 sat_menus_skipped(UNUSED s16 arg, UNUSED s32 reg) {
    return sat_skip_menus != 0;
}

extern const LevelScript level_script_entry[];

static const LevelScript sat_entry_castle[] = {
    SET_REG(/*value*/ LEVEL_CASTLE_GROUNDS),
    EXECUTE(/*seg*/ 0x15, _scriptsSegmentRomStart, _scriptsSegmentRomEnd, level_main_scripts_entry),
    JUMP(/*target*/ level_script_entry),
};

const LevelScript level_script_entry[] = {
    INIT_LEVEL(),
    SLEEP(/*frames*/ 2),
    BLACKOUT(/*active*/ FALSE),
    CALL(/*arg*/ 0, /*func*/ sat_menus_skipped),
    JUMP_IF(/*op*/ OP_EQ, /*arg*/ 1, sat_entry_castle),
    // EXECUTE (not EXIT_AND_EXECUTE): this is the root script, so it must push a stack frame
    // for the EXITs inside level_main_scripts_entry (reached through the file select) to return to.
    EXECUTE(/*seg*/ 0x14, _menuSegmentRomStart, _menuSegmentRomEnd, level_main_menu_entry_1),
    JUMP(/*target*/ level_script_entry),
};
