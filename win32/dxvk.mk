# DXVK (third_party/dxvk, a git submodule) built natively for macOS as the d3d9 backend of the win32 target:
# Direct3D 9 -> Vulkan -> Metal (KosmicKrisp). For testing and prototyping recompiled D3D9 games; the bridge is
# runtime/d3d9_bridge.cpp. Included by win32.mk; `make dxvk` builds $(BUILD)/dxvk/libdxvk_d3d9.dylib.
DXVK_SRC   = $(W32)/../third_party/dxvk
DXVK_BUILD = $(BUILD)/dxvk-build
DXVK_OUT   = $(BUILD)/dxvk
DXVK_LIB   = $(DXVK_OUT)/libdxvk_d3d9.dylib
DXVK_INC   = -I$(DXVK_SRC)/include -I$(DXVK_SRC)/include/native/windows -I$(DXVK_SRC)/include/native/directx

dxvk: $(DXVK_LIB)
$(DXVK_LIB): $(wildcard $(W32)/../patches/dxvk/*.patch)
	@test -f $(DXVK_SRC)/meson.build || git -C $(W32)/.. submodule update --init --recursive third_party/dxvk
	@for p in $(abspath $(W32)/../patches/dxvk)/*.patch; do \
	    git -C $(DXVK_SRC) apply --reverse --check "$$p" 2>/dev/null && continue; \
	    git -C $(DXVK_SRC) apply "$$p" && echo "applied $$(basename $$p)" || exit 1; \
	done
	@test -d $(DXVK_BUILD) || meson setup $(DXVK_BUILD) $(DXVK_SRC) --buildtype=release -Denable_d3d9=true -Denable_d3d8=false \
	    -Denable_d3d10=false -Denable_d3d11=false -Denable_dxgi=false -Dnative_sdl3=disabled -Dnative_sdl2=disabled -Dnative_glfw=disabled
	ninja -C $(DXVK_BUILD) src/d3d9/libdxvk_d3d9.0.dylib
	@mkdir -p $(DXVK_OUT)
	cp $(DXVK_BUILD)/src/d3d9/libdxvk_d3d9.0.dylib $(DXVK_LIB)
	install_name_tool -id @rpath/libdxvk_d3d9.dylib $(DXVK_LIB)

.PHONY: dxvk

# DXVK's d3d11 + dxgi built natively for macOS, the backend of the d3d11 bridge (runtime/d3d11_bridge.cpp):
# Direct3D 11 -> Vulkan -> Metal (KosmicKrisp). `make dxvk11` builds $(BUILD)/dxvk/libdxvk_{d3d11,dxgi}.dylib; d3d11
# finds dxgi beside it. Only the patches the native build needs (the others are for the Windows builds).
DXVK11_PATCHES = 0001-macos-native-build.patch 0002-async-pipelines.patch 0003-macos-native-d3d11.patch
DXVK11_BUILD   = $(BUILD)/dxvk11-build
DXVK11_LIBS    = $(DXVK_OUT)/libdxvk_d3d11.dylib $(DXVK_OUT)/libdxvk_dxgi.dylib
dxvk11: $(DXVK11_LIBS)
$(DXVK11_LIBS) &: $(addprefix $(W32)/../patches/dxvk/,$(DXVK11_PATCHES))
	@test -f $(DXVK_SRC)/meson.build || git -C $(W32)/.. submodule update --init --recursive third_party/dxvk
	@for p in $(addprefix $(abspath $(W32)/../patches/dxvk)/,$(DXVK11_PATCHES)); do \
	    git -C $(DXVK_SRC) apply --reverse --check "$$p" 2>/dev/null && continue; \
	    git -C $(DXVK_SRC) apply "$$p" && echo "applied $$(basename $$p)" || exit 1; \
	done
	@test -d $(DXVK11_BUILD) || meson setup $(DXVK11_BUILD) $(DXVK_SRC) --buildtype=release -Denable_d3d9=false -Denable_d3d8=false \
	    -Denable_d3d10=false -Denable_d3d11=true -Denable_dxgi=true -Dnative_sdl3=disabled -Dnative_sdl2=disabled -Dnative_glfw=disabled
	ninja -C $(DXVK11_BUILD) src/d3d11/libdxvk_d3d11.0.dylib src/dxgi/libdxvk_dxgi.0.dylib
	@mkdir -p $(DXVK_OUT)
	cp $(DXVK11_BUILD)/src/dxgi/libdxvk_dxgi.0.dylib $(DXVK_OUT)/libdxvk_dxgi.dylib
	cp $(DXVK11_BUILD)/src/d3d11/libdxvk_d3d11.0.dylib $(DXVK_OUT)/libdxvk_d3d11.dylib
	install_name_tool -id @rpath/libdxvk_dxgi.dylib $(DXVK_OUT)/libdxvk_dxgi.dylib
	install_name_tool -id @rpath/libdxvk_d3d11.dylib -change @rpath/libdxvk_dxgi.0.dylib @loader_path/libdxvk_dxgi.dylib $(DXVK_OUT)/libdxvk_d3d11.dylib
	codesign -f -s - $(DXVK11_LIBS)

.PHONY: dxvk11
