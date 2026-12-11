THIS_ROOT:=$(shell dirname $(realpath $(lastword $(MAKEFILE_LIST))))

ifeq ($(strip $(YAUL_INSTALL_ROOT)),)
  $(error Undefined YAUL_INSTALL_ROOT (install root directory))
endif

include $(YAUL_INSTALL_ROOT)/share/build.pre.mk


BUILTIN_ASSETS=

SH_PROGRAM:= sm64sat
SH_SRCS:= \
	src/sat_main.c \
	src/sat_render.c \
	src/sat_audio.c \
	src/stubs_auto.c

# Decomp objects (built by build_objs.sh with the decomp's own headers), as an archive so the
# linker only pulls in what the game actually reaches.
LIBSM64:= $(THIS_ROOT)/obj/libsm64.a

# Custom link script: adds the DRAM cart region (see sm64sat.x)
SH_SPECS:= $(THIS_ROOT)/sm64sat.specs yaul-main.specs

AUTOPLAY?= 0
DEBUG_TEXT?= 0
PROFILE?= 0
BENCH?= 0
PCPROF?= 0
WARP?= 0
HEALTH?= 0
THUMB_X?= -1
THUMB_Y?= 0
DLDUMP?= 0
LEVELWARP?= 0
TITLEBENCH?= 0
HUD?= 1
INSTR?= 0
ACT?= 0
TOUR?= 0
RACE?= 0
LOWPOLY?= 1
SH_CFLAGS+= -Os -g -I$(THIS_ROOT)/src -DSAT_AUTOPLAY=$(AUTOPLAY) -DSAT_DEBUG_TEXT=$(DEBUG_TEXT) \
	-DSAT_PROFILE_TEXT=$(PROFILE) -DSAT_BENCH_FRAME=$(BENCH) -DSAT_PCPROF=$(PCPROF) -DSAT_WARP_FRAME=$(WARP) \
	-DSAT_DEBUG_HEALTH=$(HEALTH) -DSAT_THUMB_X=$(THUMB_X) -DSAT_THUMB_Y=$(THUMB_Y) -DSAT_DLDUMP=$(DLDUMP) -DSAT_WARP_LEVEL=$(LEVELWARP) -DSAT_TITLE_BENCH=$(TITLEBENCH) -DSAT_HUD=$(HUD) -DSAT_INSTR=$(INSTR) \
	-DSAT_BENCH_ACT=$(ACT) -DSAT_TOUR=$(TOUR) -DSAT_RACE=$(RACE) -DSAT_LOWPOLY=$(LOWPOLY)
PROFILE_WRAPS:= update_objects execute_mario_action update_camera find_floor find_wall_collisions \
	find_ceil load_object_collision_model geo_process_root \
	mtxf_mul guMtxF2L mtxf_rotate_zxy_and_translate
SH_LDFLAGS+= $(foreach f,$(PROFILE_WRAPS),-Wl,--wrap=$(f))
# Frame-rate compromises that replace decomp functions (saturn/src/sm64_lod.c)
SH_LDFLAGS+= -Wl,--wrap=init_graph_node_render_range -Wl,--wrap=cur_obj_update -Wl,--wrap=geo_switch_mario_stand_run -Wl,--wrap=load_area_terrain -Wl,--wrap=geo_switch_mario_hand \
	-Wl,--wrap=main_pool_alloc -Wl,--wrap=gd_add_to_heap -Wl,--wrap=lvl_intro_update \
	-Wl,--wrap=imin -Wl,--wrap=fatal_printf -Wl,--wrap=gdm_init -Wl,--wrap=gd_mult_mat4f -Wl,--wrap=gd_rotate_and_translate_vec3f
SH_LDFLAGS+= -Wl,--start-group $(LIBSM64) -lyaul -lgcc -Wl,--end-group

IP_VERSION:= V0.003
IP_RELEASE_DATE:= 20261027
IP_AREAS:= JTUBKAEL
IP_PERIPHERALS:= JAMKST
IP_TITLE:= SM64 SATURN TEST
IP_MASTER_STACK_ADDR:= 0x06004000
IP_SLAVE_STACK_ADDR:= 0x06001E00
IP_1ST_READ_ADDR:= 0x06004000
IP_1ST_READ_SIZE:= 0

include $(YAUL_INSTALL_ROOT)/share/build.post.iso-cue.mk

# Game data for the DRAM cart, loaded from CD by sat_main.c
cd/CART.BIN: $(SH_BUILD_PATH)/$(SH_PROGRAM).elf
	@printf -- "$(V_BEGIN_YELLOW)$(@F)$(V_END)\n"
	$(ECHO)mkdir -p cd
	$(ECHO)$(SH_OBJCOPY) -O binary --set-section-flags .cart=alloc,load,contents -j .cart $< $@

# The title screen's overlay (sm64sat.x .title), read by sat_main.c while the title runs
cd/TITLE.BIN: $(SH_BUILD_PATH)/$(SH_PROGRAM).elf
	@printf -- "$(V_BEGIN_YELLOW)$(@F)$(V_END)\n"
	$(ECHO)mkdir -p cd
	$(ECHO)$(SH_OBJCOPY) -O binary --set-section-flags .title=alloc,load,contents -j .title $< $@

# Level banks (sm64sat.x .bank_*), read by sat_main.c as a level starts
cd/BCASTLE.BIN: $(SH_BUILD_PATH)/$(SH_PROGRAM).elf
	$(ECHO)mkdir -p cd
	$(ECHO)$(SH_OBJCOPY) -O binary --set-section-flags .bank_castle=alloc,load,contents -j .bank_castle $< $@

cd/BBOB.BIN: $(SH_BUILD_PATH)/$(SH_PROGRAM).elf
	$(ECHO)mkdir -p cd
	$(ECHO)$(SH_OBJCOPY) -O binary --set-section-flags .bank_bob=alloc,load,contents -j .bank_bob $< $@

cd/BWF.BIN: $(SH_BUILD_PATH)/$(SH_PROGRAM).elf
	$(ECHO)mkdir -p cd
	$(ECHO)$(SH_OBJCOPY) -O binary --set-section-flags .bank_wf=alloc,load,contents -j .bank_wf $< $@

pre-build-iso: cd/CART.BIN cd/TITLE.BIN cd/BCASTLE.BIN cd/BBOB.BIN cd/BWF.BIN

# disc/sm64sat.cue: the disc as Mednafen opens it. libyaul's cue names the music tracks as
# audio-tracks/NN.bin, and Mednafen refuses paths with a slash in a cue sheet: here the image
# and the tracks sit together (links) under names without one.
post-build-iso:
	$(ECHO)mkdir -p disc
	$(ECHO)ln -sf ../$(SH_PROGRAM).iso disc/$(SH_PROGRAM).iso
	$(ECHO)printf 'FILE "%s" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n' $(SH_PROGRAM).iso > disc/$(SH_PROGRAM).cue
	$(ECHO)n=2; for t in $$(ls audio-tracks/*.bin 2>/dev/null | sort); do \
	    ln -sf ../$$t disc/track$$(printf %02d $$n).bin; \
	    printf 'FILE "track%02d.bin" BINARY\n  TRACK %02d AUDIO\n    INDEX 00 00:00:00\n    INDEX 01 00:02:00\n' $$n $$n >> disc/$(SH_PROGRAM).cue; \
	    n=$$((n + 1)); \
	done

# Relink when the decomp objects change (build_objs.sh rebuilds the archive)
$(SH_BUILD_PATH)/$(SH_PROGRAM).elf: $(LIBSM64)
