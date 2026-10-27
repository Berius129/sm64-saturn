// Replaces level_main_menu_entry_2 from levels/menu/script.c. The original jumps to
// "level_main_menu_entry_2 + 42", an offset that is only right for the N64 command sizes;
// with NO_SEGMENTED_MEMORY it lands mid-command and crashes. Until the act selector is
// needed, just set the current level and return.
#include <ultra64.h>
#include "sm64.h"
#include "level_commands.h"
#include "game/level_update.h"

#include "make_const_nonconst.h"

const LevelScript level_main_menu_entry_2[] = {
    CALL(/*arg*/ 0, /*func*/ lvl_set_current_level),
    EXIT(),
};
