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
     *libsm64.a:actors_common1.o(.rodata .rodata.* .data .data.*)
     PROVIDE (___cart_actors_start = .); /* characters' models: sm64_gfx.c keep_face_texture() */
     /* The shared enemies (Goombas' faces, Bob-ombs' cut-out eyes) are characters too */
     *libsm64.a:actors_common0.o(.rodata .rodata.* .data .data.*)
     EXCLUDE_FILE (*libsm64.a:actors_group1.o *libsm64.a:actors_group1_geo.o
                   *libsm64.a:actors_group3.o *libsm64.a:actors_group3_geo.o)
       *libsm64.a:actors_*.o(.rodata .rodata.* .data .data.*)
     PROVIDE (___cart_actors_end = .);
     EXCLUDE_FILE (*libsm64.a:levels_intro_*.o *libsm64.a:levels_castle_*.o *libsm64.a:levels_bob_*.o
                   *libsm64.a:levels_wf_*.o)
       *libsm64.a:levels_*.o(.rodata .rodata.* .data .data.*)
     EXCLUDE_FILE (*libsm64.a:bin_title_screen_bg.o *libsm64.a:bin_debug_level_select.o *libsm64.a:bin_outside.o
                   *libsm64.a:bin_inside.o *libsm64.a:bin_generic.o *libsm64.a:bin_grass.o
                   *libsm64.a:bin_cloud_floor_skybox.o)
       *libsm64.a:bin_*.o(.rodata .rodata.* .data .data.*)
     /* Peach's letter (castle grounds' area 1, models 12 and 13): ingame_menu.c draws it, from resident
      * code, also on the frames a warp out of the intro already brought another bank in */
     *libsm64.a:levels_castle_grounds_leveldata.o(.data.castle_grounds_seg7_dl_0700EA58
       .data.castle_grounds_seg7_dl_0700EA20 .data.castle_grounds_seg7_dl_0700E9E8
       .data.castle_grounds_seg7_texture_0700D9E8 .data.castle_grounds_seg7_texture_0700C9E8
       .data.castle_grounds_seg7_vertex_0700C968 .data.castle_grounds_seg7_vertex_0700C9A8
       .data.castle_grounds_seg7_us_dl_0700F2E8 .data.castle_grounds_seg7_us_texture_0700EAE8)
     *(.cart.symtab) /* PCPROF builds only (sat_main.c) */
     /* Object behaviors: most belong to levels not ported yet, and HWRAM ran out when the
      * castle's inside came in. Run from the cart, through the cache. */
     *libsm64.a:src_game_behavior_actions.o(.text .text.*)
     *libsm64.a:src_game_obj_behaviors.o(.text .text.*)
     *libsm64.a:src_game_obj_behaviors_2.o(.text .text.*)
     /* Code that rarely runs, or not in the levels ported (Mario's cutscene actions, dialogs and
      * the pause menu, the file and act selectors, snow and bubbles, what only loading a level
      * runs): its HWRAM holds the polygon buffers instead (sm64_gfx.c) */
     *libsm64.a:src_game_mario_actions_cutscene.o(.text .text.*)
     *libsm64.a:src_game_ingame_menu.o(.text .text.*)
     *libsm64.a:src_menu_file_select.o(.text .text.*)
     *libsm64.a:src_menu_star_select.o(.text .text.*)
     *libsm64.a:src_game_debug.o(.text .text.*)
     *libsm64.a:src_game_envfx_snow.o(.text .text.*)
     *libsm64.a:src_game_envfx_bubbles.o(.text .text.*)
     *libsm64.a:src_game_macro_special_objects.o(.text .text.*)
     *libsm64.a:src_engine_geo_layout.o(.text .text.*)
     . = ALIGN (2048);
     PROVIDE (___cart_end = .);
  } > cart

  /* The title screen (the intro level, Goddard's Mario head, title_screen.c, intro_geo.c):
   * an overlay, only there while the title runs. sat_main.c reads TITLE.BIN here then, over
   * the native meshes and the level's sound pack, which start over after it. */
  /* Level banks: each level's own data (its geometry, textures, skybox, the actor group no
   * other level loaded with it uses), all at the same address past the resident data. sat_main.c
   * reads the one a level needs from the CD (B*.BIN) as the level starts; the title's overlay
   * goes over them too. Each bank's actors come first (sm64_gfx.c actor_dl()). */
  .bank_castle ___cart_end (COPY) :
  {
     PROVIDE (___bank_castle_start = .);
     PROVIDE (___bank_castle_actors_end = .);
     *libsm64.a:levels_castle_*.o(.rodata .rodata.* .data .data.*)
     *libsm64.a:bin_outside.o(.rodata .rodata.* .data .data.*)
     *libsm64.a:bin_inside.o(.rodata .rodata.* .data .data.*)
     . = ALIGN (16);
     PROVIDE (___bank_castle_end = .);
  }
  .bank_bob ___cart_end (COPY) :
  {
     PROVIDE (___bank_bob_start = .);
     *libsm64.a:actors_group3.o(.rodata .rodata.* .data .data.*)
     *libsm64.a:actors_group3_geo.o(.rodata .rodata.* .data .data.*)
     PROVIDE (___bank_bob_actors_end = .);
     *libsm64.a:levels_bob_*.o(.rodata .rodata.* .data .data.*)
     *libsm64.a:bin_generic.o(.rodata .rodata.* .data .data.*)
     . = ALIGN (16);
     PROVIDE (___bank_bob_end = .);
  }
  .bank_wf ___cart_end (COPY) :
  {
     PROVIDE (___bank_wf_start = .);
     *libsm64.a:actors_group1.o(.rodata .rodata.* .data .data.*)
     *libsm64.a:actors_group1_geo.o(.rodata .rodata.* .data .data.*)
     PROVIDE (___bank_wf_actors_end = .);
     *libsm64.a:levels_wf_*.o(.rodata .rodata.* .data .data.*)
     *libsm64.a:bin_grass.o(.rodata .rodata.* .data .data.*)
     *libsm64.a:bin_cloud_floor_skybox.o(.rodata .rodata.* .data .data.*)
     . = ALIGN (16);
     PROVIDE (___bank_wf_end = .);
  }
  /* Where the native meshes' arena starts (gfx_native.inc) */
  PROVIDE (___banks_end = MAX (MAX (___bank_castle_end, ___bank_bob_end), ___bank_wf_end));

  .title ___cart_end (COPY) :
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
  }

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
