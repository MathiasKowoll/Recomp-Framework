# Recomp-Framework win32: build rules for 32-bit Windows games (PE32 i386 -> C -> arm64).
# A game project's Makefile sets these and includes this file:
#
#   FW        = path/to/Recomp-Framework
#   GAME_EXE  = orig.exe                  # the game's executable, DRM removed (32-bit PE)
#   APP_NAME  = MyGame
#   GAME_SRC  = src/game.c                # main(): settings, rt_init, rt_run; plus game-specific natives
#   NATIVE    = native.txt                # optional: guest functions replaced by native ones (addr name)
#   PATCHES   = patches.txt               # optional: guest instructions replaced by C (addr code)
#   include $(FW)/win32/win32.mk
#
# Targets: gen (translate), boot (link), runtime (compile check without the game), clean.

CC        ?= clang
PYTHON    ?= python3
ARCH      ?= -arch arm64
MACOS_MIN ?= 14.0
GEN_DIR   ?= gen
BUILD     ?= build
APP_NAME  ?= Game
GAME_SRC  ?= game.c
NATIVE    ?=
PATCHES   ?=
W32       = $(FW)/win32

WARN       = -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-label -Wno-parentheses-equality
W32_INC    = -I$(W32)/runtime
CFLAGS    ?= -O1 -g $(ARCH) -mmacosx-version-min=$(MACOS_MIN) $(WARN) $(W32_INC)
GEN_CFLAGS ?= -O2 -g $(ARCH) -mmacosx-version-min=$(MACOS_MIN) $(WARN) -Wno-tautological-constant-out-of-range-compare $(W32_INC)
# Some translated functions keep clang's optimiser busy for very long: in Ori DE, a 45,000-line one took about 70
# minutes at -O2 (8 seconds at -O0), and a 15,000-line one more than 9 minutes (52 seconds at -O1), while a
# 27,000-line one compiles in 30 seconds. Length does not tell them apart, so a project names them:
# GEN_FUNC_OPT = F_<address>=<flags> ..., and the generated file holding such a function is compiled with those
# flags as well (the last -O wins).
# (the awk program is a variable of its own: its commas would split the $(if))
GEN_OPT_AWK = BEGIN {n = split(list, a, " "); for (i = 1; i <= n; i++) {split(a[i], kv, "="); m[kv[1]] = kv[2]}} /^void F_[0-9a-f]+\(CPU \*c\) \{/ {f = substr($$2, 1, index($$2, "(") - 1); if (f in m) {print m[f]; exit}}
GEN_OPT = $(if $(GEN_FUNC_OPT),$$(awk -v list='$(GEN_FUNC_OPT)' '$(GEN_OPT_AWK)' $<))

TRANSLATE = $(PYTHON) $(W32)/tools/recomp_w32.py
TRANSLATE_OPTS = $(if $(NATIVE),--native $(NATIVE)) $(if $(PATCHES),--patches $(PATCHES))

gen:
	$(TRANSLATE) $(GAME_EXE) $(GEN_DIR) $(TRANSLATE_OPTS)

GEN_SRC = $(sort $(wildcard $(GEN_DIR)/code_*.c)) $(GEN_DIR)/tables.c
GEN_OBJ = $(patsubst %.c,$(BUILD)/%.o,$(GEN_SRC))
W32_HDR = $(wildcard $(W32)/runtime/*.h $(W32)/runtime/*.inc)
$(BUILD)/$(GEN_DIR)/%.o: $(GEN_DIR)/%.c $(W32)/runtime/cpu32.h $(W32)/runtime/tables32.h
	@mkdir -p $(dir $@)
	$(CC) $(GEN_CFLAGS) $(GEN_OPT) -c $< -o $@
$(BUILD)/libgame.a: $(GEN_OBJ)
	rm -f $@; ar rcs $@ $^

# DLLs translated beside the exe (the runtime's LoadLibrary finds them by file name; the project registers each with
# rt_register_module(&gmod_NAME, "file.dll") before rt_init):
#   $(eval $(call W32_MODULE,NAME,IMAGE,GEN_DIR,TRANSLATOR OPTIONS))
# adds the targets gen-NAME and $(BUILD)/libNAME.a, linked into the binary
# (MODBUILD: where the modules' objects go, by default BUILD; several binaries of one project can share them)
W32_MODULE_LIBS =
MODBUILD ?= $(BUILD)
define W32_MODULE
gen-$(1):
	$$(TRANSLATE) $(2) $(3) --module $(1) $(4)
.PHONY: gen-$(1)
$(MODBUILD)/$(3)/%.o: $(3)/%.c $$(W32)/runtime/cpu32.h $$(W32)/runtime/tables32.h
	@mkdir -p $$(dir $$@)
	$$(CC) $$(GEN_CFLAGS) $$(GEN_OPT) -c $$< -o $$@
$(MODBUILD)/lib$(1).a: $$(patsubst %.c,$$(MODBUILD)/%.o,$$(sort $$(wildcard $(3)/code_*.c)) $(3)/tables.c)
	rm -f $$@; ar rcs $$@ $$^
W32_MODULE_LIBS += $(MODBUILD)/lib$(1).a
endef

W32_RT_C ?= rt32.c native32.c imports.c kernel32.c module32.c api_ext.c api_unity.c seh32.c interp32.c crt.c user32.c misc.c com32.c dinput8.c steam32.c wmvcore.c xaudio2_9.c waveout.c dsound.c
W32_RT_M ?= cocoa32.m mtl_render.m
# the Direct3D 9 backend: dxvk (default) runs the game's D3D9 calls on DXVK + KosmicKrisp through the d3d9 bridge, for
# prototyping; none for a game with its own native renderer (no bridge, no DXVK or Vulkan in the build or the app)
D3D9_BACKEND ?= dxvk
ifeq ($(D3D9_BACKEND),dxvk)
W32_RT_CPP ?= d3d9_bridge.cpp
D3D9_LIB    = $(DXVK_LIB)
else
W32_RT_CPP ?=
D3D9_LIB    =
CFLAGS     += -DRT_NO_D3D9_BRIDGE
endif
# the Direct3D 11 backend: dxvk runs the game's d3d11/dxgi calls on DXVK native + KosmicKrisp through the d3d11 bridge
D3D11_BACKEND ?= none
ifeq ($(D3D11_BACKEND),dxvk)
W32_RT_CPP += d3d11_bridge.cpp
D3D11_LIB   = $(DXVK11_LIBS)
endif
include $(W32)/dxvk.mk
include $(W32)/ffmpeg.mk
include $(W32)/sm3msl.mk
# W32_FFMPEG=0: a game without Windows Media files (no wmvcore.c) links without FFmpeg
W32_FFMPEG ?= 1
ifeq ($(W32_FFMPEG),0)
FFMPEG_LIBS =
endif
# W32_SM3MSL=0: a game with no D3D9 Metal renderer links without the shader converter (and its submodules)
W32_SM3MSL ?= 1
ifeq ($(W32_SM3MSL),0)
SM3MSL_RT =
endif
include $(FW)/kosmickrisp.mk
RT_OBJ   = $(patsubst %.c,$(BUILD)/w32/%.o,$(W32_RT_C)) $(patsubst %.m,$(BUILD)/w32/%.o,$(W32_RT_M)) \
           $(patsubst %.cpp,$(BUILD)/w32/%.o,$(W32_RT_CPP))
# controllers: the shared GameController/XInput module of the 64-bit runtime (framework/runtime/gamepad.m)
RT_OBJ  += $(BUILD)/w32/gamepad.o
$(BUILD)/w32/gamepad.o: $(FW)/runtime/gamepad.m
	@mkdir -p $(dir $@)
	$(CC) -O1 -g $(ARCH) -mmacosx-version-min=$(MACOS_MIN) -fobjc-arc -I$(FW)/runtime -c $< -o $@
GAME_OBJ = $(patsubst %.c,$(BUILD)/game/%.o,$(GAME_SRC))
$(BUILD)/w32/%.o: $(W32)/runtime/%.c $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
# the WMV reader compiles against the FFmpeg it links (ffmpeg.mk)
$(BUILD)/w32/wmvcore.o: $(W32)/runtime/wmvcore.c $(W32_HDR) $(FFMPEG_OUT)/lib/libavcodec.a
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(FFMPEG_INC) -c $< -o $@
$(BUILD)/w32/%.o: $(W32)/runtime/%.m $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
# the d3d9 bridge uses DXVK's native Windows headers (C++; their BOOL clashes with Objective-C's, so AppKit code
# stays in .m files)
$(BUILD)/w32/%.o: $(W32)/runtime/%.cpp $(W32_HDR)
	@mkdir -p $(dir $@)
	clang++ -std=c++17 -O1 -g $(ARCH) -mmacosx-version-min=$(MACOS_MIN) $(WARN) $(W32_INC) $(DXVK_INC) -c $< -o $@
$(BUILD)/w32/d3d11_bridge.o: $(W32)/runtime/d3d11_methods.inc
$(BUILD)/game/%.o: %.c $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

FRAMEWORKS ?= -framework CoreFoundation -framework AppKit -framework QuartzCore -framework Metal -framework MetalKit \
              -framework AudioToolbox -framework CoreAudio -framework GameController -framework CoreHaptics
# the modules' libraries are listed after this file is included (second expansion sees them)
.SECONDEXPANSION:
$(BUILD)/$(APP_NAME): $(BUILD)/libgame.a $(RT_OBJ) $(GAME_OBJ) $(SM3MSL_RT) $$(W32_MODULE_LIBS)
	$(CC) $(ARCH) -Wl,-export_dynamic $(RT_OBJ) $(GAME_OBJ) $(BUILD)/libgame.a $(W32_MODULE_LIBS) $(SM3MSL_RT) $(FFMPEG_LIBS) $(FRAMEWORKS) -lc++ -o $@
boot: $(BUILD)/$(APP_NAME) $(D3D9_LIB) $(D3D11_LIB)
runtime: $(RT_OBJ) $(GAME_OBJ)

# ---- macOS app (framework/tools/make_app.py): binary, the game image, the d3d9 backend, KosmicKrisp, icon ----
#   APP_FILE / APP_DISPLAY   the .app's file name / the name in the menu bar and Dock (default APP_NAME)
#   APP_IMAGE                the executable image to bundle as Resources/$(APP_IMAGE_NAME) (rt_game.image)
#   APP_ICON                 an image for the icon when the exe's own is too small (optional)
APP_FILE       ?= $(APP_NAME)
APP_DISPLAY    ?= $(APP_FILE)
BUNDLE_ID      ?= com.example.game-recomp
APP_CATEGORY   ?= public.app-category.games
APP_IMAGE      ?= $(GAME_EXE)
APP_IMAGE_NAME ?= orig.exe
APP_ICON       ?=
APP_FLAGS      ?=
#   APP_RESOURCES            more files for Contents/Resources (FILE[=NAME] ...), e.g. a native renderer's metallib
APP_RESOURCES  ?=
APP_LIBS = $(D3D9_LIB) $(D3D11_LIB)   # the DXVK backend the runtime dlopens (Contents/Frameworks), with KosmicKrisp
app: $(BUILD)/$(APP_NAME) $(APP_LIBS) $(firstword $(subst =, ,$(APP_RESOURCES)))
	@test -z "$(strip $(APP_LIBS))" || test -d $(KK_STAGE) || { echo "error: no $(KK_STAGE): run 'make kosmickrisp' first (the Vulkan driver DXVK runs on)" >&2; exit 1; }
	$(PYTHON) $(FW)/tools/make_app.py $(BUILD)/$(APP_NAME) $(GAME_EXE) "$(BUILD)/$(APP_FILE).app" --name "$(APP_NAME)" \
	    --display-name "$(APP_DISPLAY)" --bundle-id $(BUNDLE_ID) --category $(APP_CATEGORY) \
	    --resource "$(APP_IMAGE)=$(APP_IMAGE_NAME)" $(foreach r,$(APP_RESOURCES),--resource "$(r)") \
	    $(if $(strip $(APP_LIBS)),$(foreach l,$(APP_LIBS),--lib $(l)),--no-vulkan) $(if $(APP_ICON),--icon "$(APP_ICON)") $(APP_FLAGS)

clean:
	rm -rf $(BUILD)

.PHONY: gen boot runtime app clean
