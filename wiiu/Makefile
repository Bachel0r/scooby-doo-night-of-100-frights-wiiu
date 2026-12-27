# Native Wii U bootstrap target for the Scooby-Doo Refrightened port.
# Requires devkitPro with the wiiu-dev package group.
#
# Build:
#   make -C wiiu
#
# Output:
#   wiiu/scooby_refrightened_wiiu.wuhb

.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment (for example /opt/devkitpro)")
endif

TOPDIR ?= $(CURDIR)

APP_NAME       := Scooby-Doo! Night of 100 Frights
# Aroma names the save folder on the SD card after the short name: keep it, or the saves are left behind.
APP_SHORTNAME  := Scooby Refrightened
APP_AUTHOR     := Bachel0r - unofficial Wii U port
APP_ICON       := $(TOPDIR)/../launcher/refrightened-icon.png
APP_TV_SPLASH  := $(TOPDIR)/../launcher/refrightened-tv.png
APP_DRC_SPLASH := $(TOPDIR)/../launcher/refrightened-drc.png

include $(DEVKITPRO)/wut/share/wut_rules

TARGET   := scooby_refrightened_wiiu
BUILD    := build
SOURCES  := source
DATA     :=
INCLUDES := include

CFLAGS   := -g -Wall -Wextra -O2 -ffunction-sections -fdata-sections $(MACHDEP)
CFLAGS   += $(INCLUDE) -D__WIIU__ -D__WUT__ -DTARGET_PC -DMKW_WIIU_BOOTSTRAP
# Cafe OS RPX has no TLS relocation support. This port executes translated
# guest/runtime work cooperatively on one owner thread, so C++ thread-local
# caches are process-local on Wii U.
# Libraries that print their own file name must not carry the builder's folder into the game.
SOURCE_NAME ?= scooby-wiiu
CFLAGS   += -fmacro-prefix-map=$(abspath $(TOPDIR)/..)=$(SOURCE_NAME) -fmacro-prefix-map=$(shell cygpath -m $(abspath $(TOPDIR)/..) 2>/dev/null || echo /none)=$(SOURCE_NAME)
CXXFLAGS := $(CFLAGS) -Dthread_local= -std=gnu++17 -fno-rtti -I$(TOPDIR)/../wiicompiled/runtime/include -I$(TOPDIR)/../wiicompiled/aurora-main/include -I$(TOPDIR)/../wiicompiled/runtime/third_party/toml11
ASFLAGS  := -g $(ARCH)
LDFLAGS  = -g $(ARCH) $(RPXSPECS) -Wl,-Map,$(notdir $*.map)

LIBS     := -lwut
LIBDIRS  := $(PORTLIBS) $(WUT_ROOT)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT  := $(CURDIR)/$(TARGET)
export TOPDIR  := $(CURDIR)
export VPATH  := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
                  $(foreach dir,$(DATA),$(CURDIR)/$(dir)) \
                  $(TOPDIR)/../wiicompiled/runtime/third_party/libco \
                  $(TOPDIR)/../wiicompiled/runtime/src \
                  $(TOPDIR)/../wiicompiled/runtime/src/hle/input
export DEPSDIR := $(CURDIR)/$(BUILD)

CFILES   := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c))) ppc.c
CPPFILES := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp))) host_context.cpp
# Replace the diagnostics-only Memory implementation with the real runtime API.
CPPFILES := $(filter-out memory_wiiu_api.cpp,$(CPPFILES)) memory.cpp recomp_mod_loader.cpp pad.cpp
SFILES   := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES := $(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

ifeq ($(strip $(CPPFILES)),)
export LD := $(CC)
else
export LD := $(CXX)
endif

export OFILES_BIN := $(addsuffix .o,$(BINFILES))
export OFILES_SRC := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES     := $(OFILES_BIN) $(OFILES_SRC)
export HFILES_BIN := $(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                  $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                  -I$(TOPDIR)/../wiicompiled/runtime/third_party/libco \
                  -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

.PHONY: all clean translated-objects translated-link-check native-game-product native-loader-probe native-ctor-probe
all: $(BUILD)

translated-objects:
	@[ -d "$(TOPDIR)/../wiicompiled/generated/build_shards/base_common" ] || { echo "Generate the local GIHE78 build shards first"; exit 1; }
	@[ -d $(BUILD) ] || mkdir -p $(BUILD)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile translated-objects

translated-link-check:
	@[ -d "$(TOPDIR)/../wiicompiled/generated/build_shards/base_common" ] || { echo "Generate the local GIHE78 build shards first"; exit 1; }
	@[ -d $(BUILD) ] || mkdir -p $(BUILD)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile translated-link-check

# Build a separate native game product from local translation shards. This path
# is intentionally separate from the default diagnostic/bootstrap product.
native-game-product:
	@[ -d "$(TOPDIR)/../wiicompiled/generated/build_shards/base_common" ] || { echo "Generate the local GIHE78 build shards first"; exit 1; }
	@sh $(CURDIR)/tools/patch_no100f_shards.sh "$(TOPDIR)/../wiicompiled/generated/build_shards"
	@mkdir -p $(BUILD)/native-game
	@$(MAKE) --no-print-directory -C $(BUILD)/native-game -f $(CURDIR)/Makefile BUILD=native-game native-game-product LD="$(LD)" LDFLAGS="$(LDFLAGS)" LIBPATHS="$(LIBPATHS)" LIBS="$(LIBS)"

native-loader-probe:
	@mkdir -p $(BUILD)/native-game
	@$(MAKE) --no-print-directory -C $(BUILD)/native-game -f $(CURDIR)/Makefile BUILD=native-game native-loader-probe LD="$(LD)" LDFLAGS="$(LDFLAGS)" LIBPATHS="$(LIBPATHS)" LIBS="$(LIBS)"

native-ctor-probe:
	@mkdir -p $(BUILD)/native-game
	@$(MAKE) --no-print-directory -C $(BUILD)/native-game -f $(CURDIR)/Makefile BUILD=native-game native-ctor-probe LD="$(LD)" LDFLAGS="$(LDFLAGS)" LIBPATHS="$(LIBPATHS)" LIBS="$(LIBS)"

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -rf $(BUILD) $(TARGET).wuhb $(TARGET).rpx $(TARGET).elf

else

# Recursive expansion is intentional: WIIU_TRANSLATED_OBJECTS is declared
# below this branch. Immediate expansion silently dropped every translated .d
# file and allowed ABI header changes to leave stale weak inline definitions.
DEPENDS = $(OFILES:.o=.d) $(WIIU_TRANSLATED_OBJECTS:.o=.d)
# game_data_path.cpp intentionally stays on C++17; its runtime-root override avoids TOML parsing.
recomp_mod_loader.o: CXXFLAGS += -std=gnu++20
system_bridge.o: CXXFLAGS += -std=gnu++20

.PHONY: all translated-objects translated-link-check
all: $(OUTPUT).wuhb runtime-memory-compile-check.o runtime-pad-hle-compile-check.o runtime-memory-link-check.o runtime-loader-compile-check.o runtime-system-bridge-compile-check.o runtime-pad-hle-link-check.o runtime-core-link-check.o runtime-dol-loader-compile-check.o runtime-gx2-shader-compiler-compile-check.o runtime-gx2-renderer-compile-check.o runtime-gx-pixel-hle-compile-check.o runtime-gx-vertex-api-check.o runtime-gx-fifo-compile-check.o runtime-gx-vertex-hle-compile-check.o runtime-gx2-immediate-sink-compile-check.o runtime-gx-transform-hle-compile-check.o

$(OUTPUT).wuhb: $(OUTPUT).rpx
$(OUTPUT).rpx: $(OUTPUT).elf
$(OUTPUT).elf: $(OFILES)

# Compile locally generated GIHE78 PPC shards with the Espresso compiler.
# These copyrighted translation sources are produced from the player's local
# DOL, remain under the ignored generated/ directory, and are never packaged by CI.
WIIU_TRANSLATED_ROOT := $(TOPDIR)/../wiicompiled/generated/build_shards
WIIU_TRANSLATED_DIRS := base_common base_portable_sensitive base_registration base_dispatch
WIIU_TRANSLATED_SOURCES := $(foreach dir,$(WIIU_TRANSLATED_DIRS),$(wildcard $(WIIU_TRANSLATED_ROOT)/$(dir)/*.cpp))
WIIU_TRANSLATED_OBJECTS := $(patsubst $(WIIU_TRANSLATED_ROOT)/%.cpp,$(CURDIR)/translated/%.o,$(WIIU_TRANSLATED_SOURCES))
WIIU_GUEST_SYMBOL_SOURCE := $(TOPDIR)/../wiicompiled/generated/guest_symbol_table.cpp
# CI synthetic fixtures lack the generated local guest-symbol map; use the runtime's
# documented empty fallback only when that private generated table is absent.
WIIU_GUEST_SYMBOL_FALLBACK_OBJECT :=
ifeq ($(wildcard $(WIIU_GUEST_SYMBOL_SOURCE)),)
WIIU_GUEST_SYMBOL_FALLBACK_OBJECT := runtime-guest-symbol-fallback-product.o
endif
ifneq ($(wildcard $(WIIU_GUEST_SYMBOL_SOURCE)),)
WIIU_TRANSLATED_OBJECTS += $(CURDIR)/translated/generated/guest_symbol_table.o
endif

ifneq ($(filter translated-objects,$(MAKECMDGOALS)),)
ifeq ($(strip $(WIIU_TRANSLATED_SOURCES)),)
$(error No local translated shards found under $(WIIU_TRANSLATED_ROOT))
endif
endif

translated-objects: $(WIIU_TRANSLATED_OBJECTS)

.PHONY: all translated-objects translated-link-check native-game-product native-loader-probe native-ctor-probe

NATIVE_GAME_LINK_OBJECT := $(CURDIR)/translated/translated_runtime_link_check.o
NATIVE_GAME_OUTPUT := $(CURDIR)/$(TARGET)_native
RUNTIME_OS_PRODUCT_OBJECTS := runtime-os-init-product.o runtime-os-cache-product.o runtime-os-alarm-product.o runtime-os-interrupt-product.o runtime-os-time-product.o runtime-os-scheduler-product.o runtime-os-context-product.o runtime-os-sleep-product.o runtime-os-thread-product.o runtime-native-deferred-services-product.o runtime-native-closure-hle-product.o
RUNTIME_LOG_HEADER := $(TOPDIR)/../wiicompiled/runtime/include/runtime_log.h

# These product objects all include runtime_log.h through their HLE headers.
# Keep the dependency explicit because they are outside OFILES/DEPENDS and must
# be rebuilt when the Wii U logging backend changes.
$(RUNTIME_OS_PRODUCT_OBJECTS): $(RUNTIME_LOG_HEADER)

native-game-product: translated-link-check $(NATIVE_GAME_OUTPUT).wuhb

NATIVE_LOADER_PROBE_OUTPUT := $(CURDIR)/$(TARGET)_loader_probe
NATIVE_LOADER_PROBE_LINK_OBJECT := $(CURDIR)/translated/translated_runtime_loader_probe.o

native-loader-probe: translated-link-check $(NATIVE_LOADER_PROBE_OUTPUT).wuhb

$(NATIVE_LOADER_PROBE_OUTPUT).elf: OFILES := $(NATIVE_LOADER_PROBE_LINK_OBJECT) runtime-loader-probe-main.o
$(NATIVE_LOADER_PROBE_OUTPUT).elf: LDFLAGS += -Wl,--wrap=__do_global_ctors_aux
$(NATIVE_LOADER_PROBE_OUTPUT).elf: $(NATIVE_LOADER_PROBE_LINK_OBJECT) runtime-loader-probe-main.o

$(NATIVE_LOADER_PROBE_LINK_OBJECT): $(NATIVE_GAME_LINK_OBJECT)
	@mkdir -p $(dir $@)
	$(OBJCOPY) --strip-symbol=main --strip-symbol=__wrap___do_global_ctors_aux $< $@

runtime-loader-probe-main.o: $(TOPDIR)/runtime/native_loader_probe.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -c $< -o $@

NATIVE_CTOR_PROBE_OUTPUT := $(CURDIR)/$(TARGET)_ctor_probe

native-ctor-probe: translated-link-check $(NATIVE_CTOR_PROBE_OUTPUT).wuhb

$(NATIVE_CTOR_PROBE_OUTPUT).elf: OFILES := $(NATIVE_LOADER_PROBE_LINK_OBJECT) runtime-ctor-probe-main.o
$(NATIVE_CTOR_PROBE_OUTPUT).elf: LDFLAGS += -Wl,--wrap=__do_global_ctors_aux
$(NATIVE_CTOR_PROBE_OUTPUT).elf: $(NATIVE_LOADER_PROBE_LINK_OBJECT) runtime-ctor-probe-main.o

runtime-ctor-probe-main.o: $(TOPDIR)/runtime/native_ctor_probe.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -c $< -o $@

$(NATIVE_GAME_OUTPUT).elf: OFILES := $(NATIVE_GAME_LINK_OBJECT)
$(NATIVE_GAME_OUTPUT).elf: LDFLAGS += -Wl,--wrap=abort
# SD card calls go past Aroma: runtime/fsa_direct.cpp. Needs override: LDFLAGS comes from the command line here.
$(NATIVE_GAME_OUTPUT).elf: override LDFLAGS += -Wl,--wrap=FSAOpenFileEx -Wl,--wrap=FSACloseFile -Wl,--wrap=FSAGetStatFile -Wl,--wrap=FSAGetStat -Wl,--wrap=FSAReadFile -Wl,--wrap=FSAWriteFile -Wl,--wrap=FSASetPosFile -Wl,--wrap=FSAFlushFile -Wl,--wrap=FSATruncateFile -Wl,--wrap=FSAOpenDir -Wl,--wrap=FSAReadDir -Wl,--wrap=FSACloseDir -Wl,--wrap=FSAMakeDir -Wl,--wrap=FSARemove -Wl,--wrap=FSARename -Wl,--wrap=ProcUIProcessMessages -Wl,--wrap=ProcUIRegisterCallback -Wl,--wrap=__wut_clock_gettime -Wl,--wrap=__fini_wut_socket
$(NATIVE_GAME_OUTPUT).elf: $(NATIVE_GAME_LINK_OBJECT)
$(NATIVE_GAME_OUTPUT).rpx: $(NATIVE_GAME_OUTPUT).elf
	@/usr/bin/perl $(TOPDIR)/tools/patch_stwcx.pl $<
	elf2rpl $< $@
$(NATIVE_GAME_LINK_OBJECT): translated-link-check
	@test -f $@

translated-link-check: translated-objects runtime-abi-bridge-link-check.o runtime-guest-call-trace-product.o runtime-core-link-check.o runtime-entry-compile-check.o runtime-game-data-path-compile-check.o runtime-native-game-main-compile-check.o runtime-native-log-product.o runtime-fsa-direct-product.o runtime-gx-copy-compile-check.o runtime-gx2-presentation-compile-check.o runtime-gx2-shader-compiler-compile-check.o runtime-gx2-renderer-compile-check.o runtime-gx-pixel-hle-compile-check.o runtime-gx-tev-product.o runtime-gx-texture-product.o runtime-gx-objects-product.o runtime-gx-fifo-compile-check.o runtime-gx-vertex-hle-compile-check.o runtime-gx2-immediate-sink-compile-check.o runtime-gx-transform-hle-compile-check.o runtime-gx-frame-hle-compile-check.o runtime-gx-display-list-hle-compile-check.o runtime-gx-stubs-hle-compile-check.o runtime-gx-lighting-product.o runtime-host-context-product.o runtime-fiber-manager-product.o runtime-libco-product.o runtime-product-descriptor-product.o runtime-fatal-services-product.o runtime-ppc-helpers-product.o runtime-ppc-quantized-product.o runtime-fpu-helpers-product.o runtime-det-clock-product.o $(RUNTIME_OS_PRODUCT_OBJECTS) runtime-gc-hw-product.o runtime-gx-init-product.o runtime-gx-utils-product.o runtime-native-vi-frame-product.o runtime-native-vi-core-product.o runtime-native-vi-wait-product.o runtime-audio-hle-product.o runtime-ax-mix-product.o runtime-ax-memory-product.o runtime-ax-effects-product.o runtime-music-attenuation-product.o runtime-audio-backend-wiiu-product.o runtime-native-guest-write-product.o runtime-dvd-product.o runtime-card-gc-product.o runtime-card-wiiu-product.o runtime-skin-blend-product.o runtime-cryptlib-product.o runtime-iterhash-product.o runtime-sha-product.o runtime-cpu-product.o runtime-misc-product.o runtime-allocate-product.o runtime-fips-product.o $(WIIU_GUEST_SYMBOL_FALLBACK_OBJECT) runtime-pad-hle-product.o runtime-controller-input-product.o runtime-cutscene-product.o runtime-extras-product.o runtime-map-product.o runtime-pointer-product.o runtime-settings-product.o runtime-notice-product.o
	$(LD) -r $(WIIU_TRANSLATED_OBJECTS) $(WIIU_GUEST_SYMBOL_FALLBACK_OBJECT) runtime-abi-bridge-link-check.o runtime-guest-call-trace-product.o runtime-host-context-product.o runtime-fiber-manager-product.o runtime-libco-product.o runtime-product-descriptor-product.o runtime-fatal-services-product.o runtime-ppc-helpers-product.o runtime-ppc-quantized-product.o runtime-fpu-helpers-product.o runtime-det-clock-product.o $(RUNTIME_OS_PRODUCT_OBJECTS) runtime-gc-hw-product.o runtime-gx-init-product.o runtime-gx-utils-product.o runtime-native-vi-frame-product.o runtime-native-vi-core-product.o runtime-native-vi-wait-product.o runtime-audio-hle-product.o runtime-ax-mix-product.o runtime-ax-memory-product.o runtime-ax-effects-product.o runtime-music-attenuation-product.o runtime-audio-backend-wiiu-product.o runtime-native-guest-write-product.o runtime-dvd-product.o runtime-card-gc-product.o runtime-card-wiiu-product.o runtime-skin-blend-product.o runtime-cryptlib-product.o runtime-iterhash-product.o runtime-sha-product.o runtime-cpu-product.o runtime-misc-product.o runtime-allocate-product.o runtime-fips-product.o runtime-core-link-check.o runtime-entry-compile-check.o runtime-game-data-path-compile-check.o runtime-native-game-main-compile-check.o runtime-native-log-product.o runtime-fsa-direct-product.o runtime-gx-copy-compile-check.o runtime-gx2-presentation-compile-check.o runtime-gx2-shader-compiler-compile-check.o runtime-gx2-renderer-compile-check.o runtime-gx-pixel-hle-compile-check.o runtime-gx-tev-product.o runtime-gx-texture-product.o runtime-gx-objects-product.o runtime-gx-fifo-compile-check.o runtime-gx-vertex-hle-compile-check.o runtime-gx2-immediate-sink-compile-check.o runtime-gx-transform-hle-compile-check.o runtime-gx-frame-hle-compile-check.o runtime-gx-display-list-hle-compile-check.o runtime-gx-stubs-hle-compile-check.o runtime-gx-lighting-product.o runtime-pad-hle-product.o runtime-controller-input-product.o runtime-cutscene-product.o runtime-extras-product.o runtime-map-product.o runtime-pointer-product.o runtime-settings-product.o runtime-notice-product.o -o $(CURDIR)/translated/translated_runtime_link_check.o
	@echo "Unresolved symbols remaining in synthetic runtime link (first 200):"
	@$(DEVKITPPC)/bin/powerpc-eabi-nm -u $(CURDIR)/translated/translated_runtime_link_check.o | sort -u | awk 'NR <= 200 { print } END { print "Undefined symbol count: " NR }'

WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE :=
ifeq ($(WIIU_SYNTHETIC_RUNTIME_CONFIG),1)
WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE := -I$(TOPDIR)/fixtures/runtime-config
endif

runtime-abi-bridge-link-check.o: $(TOPDIR)/../wiicompiled/runtime/src/abi_bridge.cpp
	$(CXX) $(CXXFLAGS) $(INCLUDE) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-guest-call-trace-product.o: $(TOPDIR)/../wiicompiled/runtime/src/guest_call_trace.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -c $< -o $@

# Compile the native Cafe OS handoff without bootstrap-only HLE registration mode.
runtime-entry-compile-check.o: $(TOPDIR)/runtime/native_entry.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Compile the SD-backed native boot/crash logger used by the physical game product.
runtime-fsa-direct-product.o: $(TOPDIR)/runtime/fsa_direct.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -c $< -o $@

runtime-native-log-product.o: $(TOPDIR)/runtime/native_log.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -c $< -o $@

# Compile the non-diagnostic game application entry that calls the translated runtime handoff.
runtime-native-game-main-compile-check.o: $(TOPDIR)/runtime/native_game_main.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -c $< -o $@

# Compile the Wii U GXCopyDisp HLE and link it to the native TV-frame boundary.
runtime-gx-copy-compile-check.o: $(TOPDIR)/runtime/gx_copy_wiiu.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Compile the local SD data-root provider used directly by the native game handoff.
runtime-game-data-path-compile-check.o: $(TOPDIR)/source/game_data_path.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Compile the real GX vertex/state HLE on Espresso before wiring it to the native sink.
runtime-gx-vertex-hle-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_vertex.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Compile the real FIFO HLE against Wii U GX declarations. This catches target-only
# header/API issues before a native GX2 backend links the parser.
runtime-gx-fifo-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_fifo.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Verify Wii U sees GX vertex submissions as software hooks, never direct MMIO stores.
runtime-gx-vertex-api-check.o: $(TOPDIR)/fixtures/gx_vertex_api_fixture.cpp
	$(CXX) $(CXXFLAGS) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/aurora-main/include -c $< -o $@
	@$(DEVKITPPC)/bin/powerpc-eabi-nm -u $@ | grep -q 'GXPosition3f32'

# Compile the Wii U sink for decoded immediate-mode GX attributes.
runtime-gx2-immediate-sink-compile-check.o: $(TOPDIR)/runtime/gx2_immediate_sink.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -c $< -o $@

# Compile native-mode display-list, frame, and FIFO helper HLE units.
runtime-gx-frame-hle-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_frame.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-gx-display-list-hle-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_dl.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-gx-stubs-hle-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_stubs.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@


# Link the real GX lighting/channel HLE and retain its state for the native GX2 path.
runtime-gx-lighting-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_lighting.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Compile the real GX pixel HLE used to maintain depth-test state.
runtime-gx-pixel-hle-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_pixel.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Link the real GX TEV HLE so native draws use state captured from guest material setup.
runtime-gx-tev-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_tev.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Link native texture object/TLUT HLE so GX2 texture cache receives guest textures.
runtime-gx-texture-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_texture.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

# Link the texture-object metadata cache used by the native GX texture HLE.
runtime-gx-objects-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_objects.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

# Compile the real GX transform HLE used to maintain GX position/projection state.
runtime-gx-transform-hle-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_transform.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Compile the native GX2 vertex-buffer/pipeline submission component.
runtime-gx2-renderer-compile-check.o: $(TOPDIR)/runtime/gx2_renderer.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -c $< -o $@

# Compile the dynamic CafeGLSL loader used by the future native GX2 renderer.
# No compiler RPL or game data is needed for this compile boundary check.
runtime-gx2-shader-compiler-compile-check.o: $(TOPDIR)/runtime/gx2_shader_compiler.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -c $< -o $@

# Compile the native Cafe OS/GX2 TV surface lifecycle independently of game data.
runtime-gx2-presentation-compile-check.o: $(TOPDIR)/runtime/gx2_presentation.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -c $< -o $@

# Optimization for the translated game code: game shards (base_common, base_dispatch) use
# WIIU_SHARD_OPT_FAST (-O2: ~2-3 ms more slack per frame in the hub than -O1, 2026-12-21),
# except WIIU_O1_SHARDS. base_common/shard_19aa9532a460069e3aa04cb1 hangs at the legal screen
# at -O2 (found by bisecting; cause inside that shard not yet known). Registration tables stay
# -O1. Changing these needs the affected translated/**/*.o deleted (flags are not tracked).
# Translated shards carry no debug info by default (6.5 MB an object with it; crash reports name
# guest functions from the symbol table). WIIU_SHARD_DEBUG=-g brings it back.
WIIU_SHARD_DEBUG ?= -g0
WIIU_SHARD_OPT ?= -O1
WIIU_SHARD_OPT_FAST ?= -O2 -fno-strict-aliasing -fwrapv
WIIU_O1_SHARDS ?= base_common/shard_19aa9532a460069e3aa04cb1
WIIU_SHARD_FLAGS = $(if $(and $(filter base_common/% base_dispatch/%,$*),$(if $(filter $*,$(WIIU_O1_SHARDS)),,1)),$(WIIU_SHARD_OPT_FAST),$(WIIU_SHARD_OPT))

$(CURDIR)/translated/%.o: $(WIIU_TRANSLATED_ROOT)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(WIIU_SHARD_DEBUG) -Wall -Wextra $(WIIU_SHARD_FLAGS) -ffunction-sections -fdata-sections -MMD -MP -MF $(@:.o=.d) $(MACHDEP) $(INCLUDE) -D__WIIU__ -D__WUT__ -Dthread_local= -std=gnu++17 -I$(TOPDIR)/../wiicompiled -I$(TOPDIR)/../wiicompiled/runtime/include -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party -I$(TOPDIR)/../wiicompiled/runtime/third_party/libco -I$(TOPDIR)/../wiicompiled/runtime/third_party/toml11 -I$(TOPDIR)/../wiicompiled/aurora-main/include -c $< -o $@

$(CURDIR)/translated/generated/guest_symbol_table.o: $(WIIU_GUEST_SYMBOL_SOURCE)
	@mkdir -p $(dir $@)
	$(CXX) -g -Wall -Wextra -O1 -ffunction-sections -fdata-sections -MMD -MP -MF $(@:.o=.d) $(MACHDEP) $(INCLUDE) -D__WIIU__ -D__WUT__ -Dthread_local= -std=gnu++17 -I$(TOPDIR)/../wiicompiled -I$(TOPDIR)/../wiicompiled/runtime/include -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party -I$(TOPDIR)/../wiicompiled/runtime/third_party/libco -I$(TOPDIR)/../wiicompiled/runtime/third_party/toml11 -I$(TOPDIR)/../wiicompiled/aurora-main/include -c $< -o $@

# Compile the real runtime Memory implementation for Espresso as an isolated
# object as well as linking it into the diagnostic WUHB. This standalone check
# keeps the target/API boundary explicit before creating the native runtime
# product target, including the PPC rotate and Wii U jump-buffer seams.
runtime-memory-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/memory.cpp
	$(CXX) $(CXXFLAGS) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Relocatable link of the real runtime Memory implementation and Wii U
# GuestFlat backend. Unresolved loader/system services remain for the future
# runtime target, but their shared API and duplicate definitions are checked.
runtime-memory-link-check.o: runtime-memory-compile-check.o guest_flat_memory_wiiu.o
	$(LD) -r $^ -o $@

# Compile the translated runtime's actual Wii U PAD HLE branch as a boundary
# check. The same source is also linked into the bootstrap as pad.o, where a
# startup smoke test exercises its Memory and native-controller bridge calls.
runtime-pad-hle-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/input/pad.cpp
	$(CXX) $(CXXFLAGS) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Compile the actual Night of 100 Frights DOL loader for Espresso. Its Wii U
# error path uses the runtime popup seam instead of the PC SDL message box.
runtime-dol-loader-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/scooby_dol_loader.cpp
	$(CXX) $(CXXFLAGS) -std=gnu++20 -frtti $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

# Relocatable link the runtime memory, executable-write loader, SystemBridge,
# and Wii U GuestFlat backend into a single core boundary check. Generated game
# symbols and Cafe OS/product entry points intentionally remain unresolved.
runtime-core-link-check.o: runtime-memory-compile-check.o runtime-loader-compile-check.o runtime-system-bridge-compile-check.o runtime-dol-loader-compile-check.o guest_flat_memory_wiiu.o
	$(LD) -r $^ -o $@

# Relocatable link the translated PAD HLE against the native Wii U controller backend.
# This checks that the real HLE's bridge calls resolve to the backend already used by
# the bootstrap. Runtime registry and generated game symbols intentionally remain external.
runtime-guest-symbol-fallback-product.o: $(TOPDIR)/../wiicompiled/runtime/cmake/guest_symbol_table_stub.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -c $< -o $@

# Product closure: use the runtime's real scheduler, guest memory, product descriptor,
# and SHA-256 implementation instead of diagnostic-only substitutes.
runtime-host-context-product.o: $(TOPDIR)/../wiicompiled/runtime/src/host_context.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party/libco -c $< -o $@

runtime-fiber-manager-product.o: $(TOPDIR)/../wiicompiled/runtime/src/fiber_manager.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party -I$(TOPDIR)/../wiicompiled/runtime/third_party/libco -c $< -o $@

runtime-libco-product.o: $(TOPDIR)/../wiicompiled/runtime/third_party/libco/ppc.c
	$(CC) $(CFLAGS) -I$(TOPDIR)/../wiicompiled/runtime/third_party/libco -c $< -o $@

runtime-product-descriptor-product.o: $(TOPDIR)/../wiicompiled/runtime/src/product/base_product.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-fatal-services-product.o: $(TOPDIR)/runtime/native_fatal_services.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/include -c $< -o $@

runtime-ppc-helpers-product.o: $(TOPDIR)/../wiicompiled/runtime/src/ppc_helpers.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-ppc-quantized-product.o: $(TOPDIR)/../wiicompiled/runtime/src/ppc_quantized.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-fpu-helpers-product.o: $(TOPDIR)/../wiicompiled/runtime/src/fpu_helpers.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-os-init-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/os/os_init.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-os-cache-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/os/os_cache.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-det-clock-product.o: $(TOPDIR)/../wiicompiled/runtime/src/det_clock.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-os-alarm-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/os/os_alarm.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-os-interrupt-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/os/os_interrupt.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -I$(TOPDIR)/../wiicompiled -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-os-time-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/os/os_time.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -I$(TOPDIR)/../wiicompiled -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-os-scheduler-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/os/os_scheduler.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -I$(TOPDIR)/../wiicompiled -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-os-context-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/os/os_context.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -I$(TOPDIR)/../wiicompiled -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-os-sleep-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/os/os_sleep.cpp
	$(CXX) $(filter-out -std=gnu++17 -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -std=gnu++20 -I$(TOPDIR)/../wiicompiled -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-os-thread-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/os/os_thread.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -I$(TOPDIR)/../wiicompiled -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-native-deferred-services-product.o: $(TOPDIR)/runtime/native_deferred_services.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -c $< -o $@

# Cafe-safe replacements for desktop-only HLE overrides the translator excluded
# (GX pokes, OS panic/exit, console writes, font encode, RenderWare camera/im3d, CARD).
runtime-native-closure-hle-product.o: $(TOPDIR)/runtime/native_closure_hle.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-gx-init-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_init.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-native-vi-frame-product.o: $(TOPDIR)/runtime/native_vi_frame.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -c $< -o $@

runtime-native-vi-core-product.o: $(TOPDIR)/runtime/native_vi_core.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-native-audio-core-product.o: $(TOPDIR)/runtime/native_audio_core.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# AX/DSP HLE and AI DMA (desktop audio path) with a sndcore2 output backend.
runtime-audio-hle-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/audio/audio.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/src/hle/audio -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-ax-mix-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/audio/ax_mix.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/src/hle/audio -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-ax-memory-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/audio/ax_memory.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/src/hle/audio -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-ax-effects-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/audio/ax_effects.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/src/hle/audio -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-music-attenuation-product.o: $(TOPDIR)/../wiicompiled/runtime/src/music_attenuation.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/src/hle/audio -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-audio-backend-wiiu-product.o: $(TOPDIR)/runtime/audio_backend_wiiu.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/src/hle/audio -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-gc-hw-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/os/gc_hw.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-native-vi-wait-product.o: $(TOPDIR)/runtime/native_vi_wait.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-pad-hle-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/input/pad.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-cutscene-product.o: $(TOPDIR)/runtime/cutscene_wiiu.cpp $(TOPDIR)/runtime/cutscene_csn.h
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-extras-product.o: $(TOPDIR)/runtime/extras_wiiu.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-pointer-product.o: $(TOPDIR)/runtime/pointer_wiiu.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-settings-product.o: $(TOPDIR)/runtime/settings_wiiu.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-notice-product.o: $(TOPDIR)/runtime/notice_wiiu.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-map-product.o: $(TOPDIR)/runtime/map_wiiu.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

runtime-controller-input-product.o: $(TOPDIR)/source/controller_input.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/include -c $< -o $@

runtime-native-guest-write-product.o: $(TOPDIR)/runtime/native_guest_write.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/include -c $< -o $@

runtime-dvd-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/storage/dvd.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-card-gc-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/storage/card_gc.cpp $(TOPDIR)/runtime/card_host_wiiu.h
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-card-wiiu-product.o: $(TOPDIR)/runtime/card_wiiu.cpp $(TOPDIR)/runtime/card_host_wiiu.h
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -I$(TOPDIR)/runtime -c $< -o $@

runtime-skin-blend-product.o: $(TOPDIR)/runtime/skin_blend_wiiu.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -O3 -c $< -o $@

runtime-gx-utils-product.o: $(TOPDIR)/../wiicompiled/runtime/src/hle/gx/gx_utils.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) $(WIIU_RUNTIME_CONFIG_FIXTURE_INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-cryptlib-product.o: $(TOPDIR)/../wiicompiled/runtime/third_party/cryptopp/cryptlib.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -frtti -DCRYPTOPP_DISABLE_ASM -DCRYPTOPP_DISABLE_POWER8 $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-iterhash-product.o: $(TOPDIR)/../wiicompiled/runtime/third_party/cryptopp/iterhash.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -frtti -DCRYPTOPP_DISABLE_ASM -DCRYPTOPP_DISABLE_POWER8 $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-allocate-product.o: $(TOPDIR)/../wiicompiled/runtime/third_party/cryptopp/allocate.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -frtti -DCRYPTOPP_DISABLE_ASM -DCRYPTOPP_DISABLE_POWER8 $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-fips-product.o: $(TOPDIR)/../wiicompiled/runtime/third_party/cryptopp/fips140.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -frtti -DCRYPTOPP_DISABLE_ASM -DCRYPTOPP_DISABLE_POWER8 $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-sha-product.o: $(TOPDIR)/../wiicompiled/runtime/third_party/cryptopp/sha.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -frtti -DCRYPTOPP_DISABLE_ASM -DCRYPTOPP_DISABLE_POWER8 $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-cpu-product.o: $(TOPDIR)/../wiicompiled/runtime/third_party/cryptopp/cpu.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -frtti -DCRYPTOPP_DISABLE_ASM -DCRYPTOPP_DISABLE_POWER8 $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-misc-product.o: $(TOPDIR)/../wiicompiled/runtime/third_party/cryptopp/misc.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -frtti -DCRYPTOPP_DISABLE_ASM -DCRYPTOPP_DISABLE_POWER8 $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-power8-product.o: $(TOPDIR)/../wiicompiled/runtime/third_party/cryptopp/power8_ppc.cpp
	$(CXX) $(filter-out -DMKW_WIIU_BOOTSTRAP,$(CXXFLAGS)) -frtti $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/third_party -c $< -o $@

runtime-pad-hle-link-check.o: runtime-pad-hle-compile-check.o controller_input.o
	$(LD) -r $^ -o $@

# Compile the real runtime loader's executable-write policy for Espresso.
# It remains separate until the full runtime owns HLE/error services.
runtime-loader-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/recomp_mod_loader.cpp
	$(CXX) $(CXXFLAGS) -std=gnu++20 $(INCLUDE) -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

# Compile the real SystemBridge translation unit, including the GIHE78
# guest title-code default. Linking still requires generated game symbols.
runtime-system-bridge-compile-check.o: $(TOPDIR)/../wiicompiled/runtime/src/system_bridge.cpp
	$(CXX) $(CXXFLAGS) -std=gnu++20 $(INCLUDE) -I$(TOPDIR)/runtime -I$(TOPDIR)/../wiicompiled/runtime/src -c $< -o $@

$(OFILES_SRC): $(HFILES_BIN)

-include $(DEPENDS)
endif

