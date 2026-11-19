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
SH_CFLAGS+= -Os -I$(THIS_ROOT)/src -DSAT_AUTOPLAY=$(AUTOPLAY) -DSAT_DEBUG_TEXT=$(DEBUG_TEXT) \
	-DSAT_PROFILE_TEXT=$(PROFILE) -DSAT_BENCH_FRAME=$(BENCH) -DSAT_PCPROF=$(PCPROF) -DSAT_WARP_FRAME=$(WARP)
PROFILE_WRAPS:= update_objects execute_mario_action update_camera find_floor find_wall_collisions \
	find_ceil load_object_collision_model geo_process_root \
	mtxf_mul guMtxF2L mtxf_rotate_zxy_and_translate
SH_LDFLAGS+= $(foreach f,$(PROFILE_WRAPS),-Wl,--wrap=$(f))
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

pre-build-iso: cd/CART.BIN

# Relink when the decomp objects change (build_objs.sh rebuilds the archive)
$(SH_BUILD_PATH)/$(SH_PROGRAM).elf: $(LIBSM64)
