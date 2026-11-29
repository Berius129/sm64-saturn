/* Generated from libyaul's yaul.x; adds the DRAM cart region. */
/*
 * Copyright (c)
 * See LICENSE for details.
 *
 * Joe Fenton <jlfenton65@gmail.com>
 * Israel Jacquez <mrkotfw@gmail.com>
 */

OUTPUT_FORMAT ("elf32-sh")
OUTPUT_ARCH (sh)
EXTERN (_start)
ENTRY (_start)
SEARCH_DIR ("$YAUL_INSTALL_ROOT/$YAUL_ARCH_SH_PREFIX/lib");

MEMORY {
  ram (Wx) : ORIGIN = 0x06004000, LENGTH = 0x000FC000
  /* 4 MB DRAM cartridge, cached mirror */
  cart (Wx) : ORIGIN = 0x02400000, LENGTH = 0x00400000
  /* Low work RAM: slower than HWRAM and not reachable by SCU DMA */
  lwram (Wx) : ORIGIN = 0x00200000, LENGTH = 0x00100000
}

SECTIONS
{
  /* Big read-mostly game data (animations, models, level data) lives in the DRAM cart.
   * COPY keeps it out of the 1st-read binary; the Makefile extracts it to CART.BIN and
   * sat_main.c loads it from CD before starting the game. */
  .cart ORIGIN (cart) (COPY) :
  {
     PROVIDE (___cart_start = .);
     *libsm64.a:assets_*.o(.rodata .rodata.* .data .data.*)
     /* Mario, and the objects every level shares (doors and their star signs, coins...): not in
      * the range below */
     *libsm64.a:actors_group0.o(.rodata .rodata.* .data .data.*)
     *libsm64.a:actors_common0.o(.rodata .rodata.* .data .data.*)
     *libsm64.a:actors_common1.o(.rodata .rodata.* .data .data.*)
     PROVIDE (___cart_actors_start = .); /* characters' models: sm64_gfx.c keep_face_texture() */
     *libsm64.a:actors_*.o(.rodata .rodata.* .data .data.*)
     PROVIDE (___cart_actors_end = .);
     EXCLUDE_FILE (*libsm64.a:levels_intro_*.o) *libsm64.a:levels_*.o(.rodata .rodata.* .data .data.*)
     EXCLUDE_FILE (*libsm64.a:bin_title_screen_bg.o *libsm64.a:bin_debug_level_select.o) *libsm64.a:bin_*.o(.rodata .rodata.* .data .data.*)
     *(.cart.symtab) /* PCPROF builds only (sat_main.c) */
     /* Object behaviors: most belong to levels not ported yet, and HWRAM ran out when the
      * castle's inside came in. Run from the cart, through the cache. */
     *libsm64.a:src_game_behavior_actions.o(.text .text.*)
     *libsm64.a:src_game_obj_behaviors.o(.text .text.*)
     *libsm64.a:src_game_obj_behaviors_2.o(.text .text.*)
     . = ALIGN (2048);
     PROVIDE (___cart_end = .);
  } > cart

  /* The title screen (the intro level, Goddard's Mario head, title_screen.c, intro_geo.c):
   * an overlay, only there while the title runs. sat_main.c reads TITLE.BIN here then, over
   * the native meshes and the level's sound pack, which start over after it. */
  .title (COPY) :
  {
     PROVIDE (___title_start = .);
     *libsm64.a:src_goddard_*.o(.text .text.* .rodata .rodata.* .data .data.* .bss .bss.* COMMON)
     *libsm64.a:src_menu_title_screen.o(.text .text.* .rodata .rodata.* .data .data.* .bss .bss.* COMMON)
     *libsm64.a:src_menu_intro_geo.o(.text .text.* .rodata .rodata.* .data .data.* .bss .bss.* COMMON)
     *libsm64.a:levels_intro_*.o(.text .text.* .rodata .rodata.* .data .data.* .bss .bss.* COMMON)
     *libsm64.a:bin_title_screen_bg.o(.rodata .rodata.* .data .data.*)
     *libsm64.a:bin_debug_level_select.o(.rodata .rodata.* .data .data.*)
     *(.title_data) /* the title's sound samples (sm64_title_sfx.c) */
     . = ALIGN (16);
     PROVIDE (___title_end = .);
  } > cart

  /* Big zero-initialized buffers that never go through SCU DMA. The decomp's main memory
   * pool starts at ___lwram_end (sat_main.c). */
  .lwram (NOLOAD) :
  {
     *(.lwram .lwram.*)
     . = ALIGN (16);
     PROVIDE (___lwram_end = .);
  } > lwram

  .text :
  {
     *(.text)
     *(.text.*)
     *(.gnu.linkonce.t.*)

     INCLUDE ldscripts/yaul-c++.x

     . = ALIGN (4);
  }

  .rodata :
  {
     . = ALIGN (16);

     *(.rdata)
     *(.rodata)
     *(.rodata.*)
     *(.gnu.linkonce.r.*)
  }

  .data :
  {
     . = ALIGN (16);

     *(.data)
     *(.data.*)
     *(.gnu.linkonce.d.*)
     SORT (CONSTRUCTORS)
     *(.sdata)
     *(.sdata.*)
     *(.gnu.linkonce.s.*)
  }

  .bss :
  {
     . = ALIGN (16);
     PROVIDE (___bss_start = .);

     *(.bss)
     *(.bss.*)
     *(.gnu.linkonce.b.*)
     *(.sbss)
     *(.sbss.*)
     *(.gnu.linkonce.sb.*)
     *(.scommon)
     *(COMMON)

     . = ALIGN (16);
     PROVIDE (___bss_end = .);
  }

  .uncached (0x20000000 | ___bss_end) : AT (___bss_end)
  {
     *(.uncached)
     *(.uncached.*)

     . = ALIGN (4);
  }

  /* Back to cached addresses */
  ___end = ___bss_end + SIZEOF (.uncached);
}
