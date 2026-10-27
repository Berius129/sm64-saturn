// Replaces levels/entry.c: skip the intro, file select and act select and
// drop Mario straight into Castle Grounds.
#include <ultra64.h>
#include "sm64.h"
#include "segment_symbols.h"
#include "level_commands.h"
#include "level_table.h"

#include "levels/scripts.h"

#include "make_const_nonconst.h"

const LevelScript level_script_entry[] = {
    INIT_LEVEL(),
    SLEEP(/*frames*/ 2),
    BLACKOUT(/*active*/ FALSE),
    SET_REG(/*value*/ LEVEL_CASTLE_GROUNDS),
    // EXECUTE (not EXIT_AND_EXECUTE): this is the root script, so it must push a stack frame
    // for the EXITs inside level_main_scripts_entry to return to.
    EXECUTE(/*seg*/ 0x15, _scriptsSegmentRomStart, _scriptsSegmentRomEnd, level_main_scripts_entry),
    JUMP(/*target*/ level_script_entry),
};
