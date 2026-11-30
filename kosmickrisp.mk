# KosmicKrisp (Mesa's Vulkan driver for Metal) built from source with the framework's patches (patches/mesa).
# Shared by the x86-64 target (recomp.mk) and the win32 target (win32/win32.mk, for its DXVK d3d9 backend).
# Needs FW, BUILD, MACOS_MIN. `make kosmickrisp` stages the driver, loader and ICD json in $(BUILD)/kosmickrisp.
# Needs: brew install llvm libclc spirv-llvm-translator; the Vulkan SDK in /usr/local (static SPIRV-Tools).
MESA_DIR ?= external/mesa
MESA_REF ?= main
KK_STAGE = $(BUILD)/kosmickrisp
# The driver targets the app's minimum macOS, like the runtime: without it, clang targets the build Mac's macOS,
# its @available(macOS 27, *) checks compile to "always", and on macOS 26 Metal throws on the first texture view
# (-[MTLTextureViewDescriptor setMinLOD:]: unrecognized selector). Meson keeps these from the first setup:
# remove $(MESA_DIR)/build after changing MACOS_MIN.
KK_MIN = -mmacosx-version-min=$(MACOS_MIN)
kosmickrisp:
	@test -d $(MESA_DIR) || git clone --depth 1 --branch $(MESA_REF) https://gitlab.freedesktop.org/mesa/mesa.git $(MESA_DIR)
	@test -x external/mesa-venv/bin/python || { /opt/homebrew/bin/python3 -m venv external/mesa-venv && external/mesa-venv/bin/pip install -q mako packaging pyyaml; }
	@test -d $(MESA_DIR)/build || MACOSX_DEPLOYMENT_TARGET=$(MACOS_MIN) PATH="/opt/homebrew/opt/llvm/bin:$(CURDIR)/external/mesa-venv/bin:$$PATH" meson setup $(MESA_DIR)/build $(MESA_DIR) \
	    --prefix=$(CURDIR)/external/kk-install --buildtype=release -Db_ndebug=true -Dplatforms=macos -Dvulkan-drivers=kosmickrisp \
	    -Dgallium-drivers= -Dopengl=false -Dzstd=disabled --prefer-static --pkg-config-path=/usr/local/lib/pkgconfig \
	    -Dc_args=$(KK_MIN) -Dcpp_args=$(KK_MIN) -Dobjc_args=$(KK_MIN) -Dc_link_args=$(KK_MIN) -Dcpp_link_args=$(KK_MIN) -Dobjc_link_args=$(KK_MIN)
	@for p in $(abspath $(FW))/patches/mesa/*.patch; do \
	    git -C $(MESA_DIR) apply --reverse --check "$$p" 2>/dev/null && continue; \
	    git -C $(MESA_DIR) apply "$$p" && echo "applied $$(basename $$p)" || exit 1; \
	done
	MACOSX_DEPLOYMENT_TARGET=$(MACOS_MIN) PATH="/opt/homebrew/opt/llvm/bin:$(CURDIR)/external/mesa-venv/bin:$$PATH" ninja -C $(MESA_DIR)/build install
	$(MAKE) kosmickrisp-restage
# Stage the built driver (also on its own, after a build): the driver, the loader, the ICD json, driconf files.
# (Not named kosmickrisp-stage: games define that target themselves, e.g. to copy a prebuilt driver.)
# Without the Vulkan SDK's static SPIRV-Tools the driver links Homebrew's libSPIRV-Tools.dylib: it is then copied next
# to the driver (Apache-2.0) and the driver is pointed at that copy, so the app does not need Homebrew. The loader
# comes from /usr/local (the SDK), else from Homebrew's vulkan-loader. Libraries copied from Homebrew are built for
# the build Mac's macOS: one newer than MACOS_MIN is reported, since the app would not load it on an older macOS.
kosmickrisp-restage:
	rm -rf $(KK_STAGE) && mkdir -p $(KK_STAGE)/drirc.d
	cp external/kk-install/lib/libvulkan_kosmickrisp.dylib $(KK_STAGE)/
	@spv=$$(otool -L $(KK_STAGE)/libvulkan_kosmickrisp.dylib | awk '/libSPIRV-Tools[^ ]*dylib/ && $$1 !~ /^@/ {print $$1}'); \
	if [ -n "$$spv" ]; then cp "$$spv" $(KK_STAGE)/libSPIRV-Tools.dylib && chmod u+w $(KK_STAGE)/libSPIRV-Tools.dylib && \
	    install_name_tool -id @loader_path/libSPIRV-Tools.dylib $(KK_STAGE)/libSPIRV-Tools.dylib 2>/dev/null && \
	    install_name_tool -change "$$spv" @loader_path/libSPIRV-Tools.dylib $(KK_STAGE)/libvulkan_kosmickrisp.dylib 2>/dev/null && \
	    echo "bundled $$spv" && { lic=$$(ls "$$(dirname "$$spv")"/../LICENSE* 2>/dev/null | head -1); \
	    if [ -n "$$lic" ]; then cp "$$lic" $(KK_STAGE)/LICENSE-SPIRV-Tools; else echo "warning: no SPIRV-Tools licence found next to $$spv" >&2; fi; }; fi
	@if [ -f /usr/local/lib/libvulkan.1.dylib ]; then cp /usr/local/lib/libvulkan.1.dylib $(KK_STAGE)/; else cp /opt/homebrew/lib/libvulkan.1.dylib $(KK_STAGE)/; fi
	@chmod u+w $(KK_STAGE)/libvulkan.1.dylib && install_name_tool -id @loader_path/libvulkan.1.dylib $(KK_STAGE)/libvulkan.1.dylib 2>/dev/null
	@! otool -L $(KK_STAGE)/*.dylib | grep -E '^[[:space:]]+/(opt/homebrew|usr/local)/' || \
	    { echo "error: the driver still links a library outside the system" >&2; exit 1; }
	@for d in $(KK_STAGE)/*.dylib; do m=$$(otool -l "$$d" | awk '/LC_BUILD_VERSION/ {f=1} f && $$1 == "minos" {print $$2; exit}'); \
	    if [ -n "$$m" ] && [ "$$(printf '%s\n%s\n' "$$m" "$(MACOS_MIN)" | sort -V | tail -1)" != "$(MACOS_MIN)" ]; then \
	        echo "warning: $$(basename $$d) needs macOS $$m, newer than MACOS_MIN $(MACOS_MIN): build it from source for older systems" >&2; fi; done
	codesign --force --sign - $(KK_STAGE)/*.dylib
	printf '{\n    "file_format_version": "1.0.1",\n    "ICD": { "library_path": "./libvulkan_kosmickrisp.dylib", "api_version": "1.4.0" }\n}\n' > $(KK_STAGE)/kosmickrisp_icd.json
	cp $(MESA_DIR)/src/util/00-mesa-defaults.conf $(MESA_DIR)/src/kosmickrisp/vulkan/00-kk-defaults.conf $(KK_STAGE)/drirc.d/
	git -C $(MESA_DIR) log -1 --format='mesa %H (%cd)' > $(KK_STAGE)/VERSION
	cp $(MESA_DIR)/docs/license.rst $(KK_STAGE)/LICENSE-mesa.rst
	printf 'libvulkan_kosmickrisp.dylib: KosmicKrisp from Mesa (https://mesa3d.org), MIT license, see LICENSE-mesa.rst.\nlibvulkan.1.dylib: the Khronos Vulkan loader (https://github.com/KhronosGroup/Vulkan-Loader), Apache-2.0 license.\n' > $(KK_STAGE)/THIRD_PARTY.txt
	@if [ -f $(KK_STAGE)/libSPIRV-Tools.dylib ]; then printf 'libSPIRV-Tools.dylib: SPIRV-Tools (https://github.com/KhronosGroup/SPIRV-Tools), Apache-2.0 license, see LICENSE-SPIRV-Tools.\n' >> $(KK_STAGE)/THIRD_PARTY.txt; fi
	@cat $(KK_STAGE)/VERSION
