// Replaces levels/entry.c: the title screen (its overlay read in first, sm64_title.c), then the
// file select. Unattended builds (AUTOPLAY=1) go straight into Castle Grounds.
#include <ultra64.h>
#include "sm64.h"
#include "segment_symbols.h"
#include "level_commands.h"
#include "level_table.h"

#include "levels/scripts.h"
#include "levels/menu/header.h"
#include "levels/intro/header.h"

s32 sat_title_enter_script(s16 arg, s32 reg); // sm64_title.c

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
    CALL(/*arg*/ 0, /*func*/ sat_title_enter_script),
    // EXECUTE (not EXIT_AND_EXECUTE): this is the root script, so it must push a stack frame
    // for the EXITs inside level_main_scripts_entry (reached through the file select) to return to.
    EXECUTE(/*seg*/ 0x14, _introSegmentRomStart, _introSegmentRomEnd, level_intro_splash_screen),
    JUMP(/*target*/ level_script_entry),
};
