# Native build (Linux, macOS, Windows via MSYS2/MinGW clang). One renderer for every platform: SDL3 + SDL_GPU (Vulkan, Metal, D3D12).
# Order of events for a fresh checkout:
#   scripts/fetch_imgui.sh                 fetch Dear ImGui (the launcher UI) into third_party/
#   scripts/prepare.sh "<your disc>.iso"   extract the disc, analyse default.xbe, translate it to build/lifted.c
#   make                                    compile everything into build/stw
#   ./build/stw                             the launcher opens; pick resolution, controls, and (first time) your disc image
# On Linux without the libraries installed: docker build -t stw-build docker && docker run --rm -v "$PWD":/src stw-build make
# lifted.c comes from tools/lift.py (slow to compile: ~90 s at -O1), so it is kept as its own object and only rebuilt when it changes.
CC      = clang
CXX     = clang++
BUILD   = build
OBJ     = $(BUILD)/obj
PYTHON ?= .venv/bin/python

ifeq ($(OS),Windows_NT)
  PLAT = windows
else ifeq ($(shell uname -s),Darwin)
  PLAT = macos
else
  PLAT = linux
endif

SDL_CFLAGS := $(shell pkg-config --cflags sdl3)
SDL_LIBS   := $(shell pkg-config --libs sdl3)
# glslang compiles the generated GLSL shaders to SPIR-V at run time; on macOS SPIRV-Cross then turns SPIR-V into MSL.
SHADER_LIBS := -lglslang -lglslang-default-resource-limits $(shell pkg-config --libs glslang 2>/dev/null) -lSPIRV -lSPIRV-Tools-opt -lSPIRV-Tools
ifeq ($(PLAT),macos)
  SHADER_LIBS += -lspirv-cross-c -lspirv-cross-msl -lspirv-cross-glsl -lspirv-cross-core
  EXPORT   = -Wl,-export_dynamic
  LIB_EXT  = dylib
  LIB_LINK = -shared -undefined dynamic_lookup
  SYS_LIBS = -lpthread
else ifeq ($(PLAT),linux)
  EXPORT   = -rdynamic
  LIB_EXT  = so
  LIB_LINK = -shared -fPIC
  SYS_LIBS = -lpthread -ldl -lrt -lm
else
  # stw.def: the same exports, for scripts/package_windows.sh to make an import library that names the shipped phalanx.exe
  EXPORT   = -Wl,--export-all-symbols -Wl,--out-implib,$(BUILD)/stw.lib -Wl,--output-def,$(BUILD)/stw.def
  LIB_EXT  = dll
  LIB_LINK = -shared $(BUILD)/stw.lib
  SYS_LIBS = -lws2_32 -lpthread
endif

CFLAGS  = -w -ffp-contract=off -I runtime -I $(BUILD) $(SDL_CFLAGS)
RTFLAGS = $(CFLAGS) -DSTW_RUNTIME -O1 -g

# Runtime sources (the "console"). Everything that depends on the game is generated into build/ and kept out of these.
RT_SRCS = runtime/main.c runtime/kernel.c runtime/kobj.c runtime/kfile.c runtime/lib.c runtime/nv2a.c runtime/xapi.c runtime/audio.c runtime/display.c \
          runtime/display_sdl.c runtime/input.c runtime/gpu_sdl.c runtime/shader.c runtime/vsh.c runtime/psh.c runtime/xiso.c runtime/paths.c \
          runtime/pad.c runtime/gamelib.c runtime/prepare.c runtime/sha.c runtime/fnhist.c runtime/coop.c runtime/guestmem.c runtime/update.c runtime/net.c
RT_HDRS = runtime/kernel.h runtime/rt.h runtime/lib.h runtime/gametables.h runtime/pad.h runtime/input.h runtime/paths.h runtime/plat.h \
          runtime/gpu.h runtime/display.h runtime/shader.h runtime/launcher.h runtime/prepare.h runtime/fnhist.h runtime/coop.h runtime/guestmem.h runtime/update.h runtime/net.h

# The launcher: Dear ImGui (scripts/fetch_imgui.sh) with its SDL3 and SDL_GPU backends.
IMGUI   = third_party/imgui
UI_SRCS = runtime/launcher.cpp $(IMGUI)/imgui.cpp $(IMGUI)/imgui_draw.cpp $(IMGUI)/imgui_tables.cpp $(IMGUI)/imgui_widgets.cpp \
          $(IMGUI)/backends/imgui_impl_sdl3.cpp $(IMGUI)/backends/imgui_impl_sdlgpu3.cpp
UI_OBJS = $(patsubst %.cpp,$(OBJ)/%.o,$(UI_SRCS))
CXXFLAGS = -w -O2 -std=c++17 -I runtime -I $(IMGUI) $(SDL_CFLAGS)

LIBS = $(SDL_LIBS) $(SHADER_LIBS) $(SYS_LIBS)

all: $(BUILD)/stw

$(IMGUI)/imgui.cpp:
	scripts/fetch_imgui.sh
# The other ImGui sources come with imgui.cpp; without a rule of their own a parallel first build stops before they are fetched.
$(filter-out $(IMGUI)/imgui.cpp,$(filter $(IMGUI)/%,$(UI_SRCS))): $(IMGUI)/imgui.cpp
	@:

$(OBJ)/%.o: %.cpp $(IMGUI)/imgui.cpp runtime/launcher.h runtime/input.h runtime/pad.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# The game version this build supports (a hash of default.xbe: the discs the launcher accepts, and what the app prepares for).
# STW_XBE_SHA256_GAME is game/default.xbe, the executable the developer build's translated code was made from; STW_XBE_SHA256_KNOWN is
# the first version in runtime/data/supported_xbe.sha256, for a build without the game (the app).
SHA256SUM := $(shell command -v sha256sum >/dev/null 2>&1 && echo sha256sum || echo 'shasum -a 256')
$(BUILD)/xbe_id.h: runtime/data/supported_xbe.sha256 $(wildcard game/default.xbe)
	@mkdir -p $(BUILD)
	@known=$$(grep -v '^#' runtime/data/supported_xbe.sha256 | awk 'NF { print $$1; exit }'); \
	game=$$( [ -f game/default.xbe ] && $(SHA256SUM) game/default.xbe | cut -c1-64 ); \
	printf '#define STW_XBE_SHA256_KNOWN "%s"\n#define STW_XBE_SHA256_GAME "%s"\n' "$$known" "$$game" > $@

$(BUILD)/libstubs.c: tools/gen_libstubs.py $(BUILD)/lifted.c.json runtime/data/libnames.txt
	$(PYTHON) tools/gen_libstubs.py game/default.xbe $(BUILD)/lifted.c.json $@

$(BUILD)/ktable.c: tools/gen_kernel.py runtime/data/xboxkrnl.def runtime/kernel.c runtime/kobj.c runtime/kfile.c
	$(PYTHON) tools/gen_kernel.py game/default.xbe $@

$(BUILD)/lifted.o: $(BUILD)/lifted.c runtime/rt.h
	$(CC) $(CFLAGS) -O1 -c $< -o $@

# Developer build: the translated code is linked into the program.
$(BUILD)/gametables.o: runtime/gametables.c $(RT_HDRS)
	$(CC) $(CFLAGS) -O1 -c $< -o $@

# Runtime objects: one set for the developer build (STW_STATIC: lifted code linked in), one for the app (loads the prepared library).
DEV_OBJS = $(patsubst runtime/%.c,$(OBJ)/dev/%.o,$(RT_SRCS))
APP_OBJS = $(patsubst runtime/%.c,$(OBJ)/app/%.o,$(RT_SRCS))
$(OBJ)/dev/%.o: runtime/%.c $(RT_HDRS) $(BUILD)/xbe_id.h
	@mkdir -p $(dir $@)
	$(CC) $(RTFLAGS) -DSTW_STATIC -c $< -o $@
$(OBJ)/app/%.o: runtime/%.c $(RT_HDRS) $(BUILD)/xbe_id.h
	@mkdir -p $(dir $@)
	$(CC) $(RTFLAGS) -fPIC -c $< -o $@
$(OBJ)/dev/%.o: $(BUILD)/%.c runtime/rt.h
	@mkdir -p $(dir $@)
	$(CC) $(RTFLAGS) -DSTW_STATIC -c $< -o $@

# the window icon is built into display_sdl.c with #embed
$(OBJ)/dev/display_sdl.o $(OBJ)/app/display_sdl.o: assets/icon.bmp

$(BUILD)/stw: $(DEV_OBJS) $(OBJ)/dev/ktable.o $(OBJ)/dev/libstubs.o $(BUILD)/lifted.o $(BUILD)/gametables.o $(UI_OBJS)
	$(CXX) -g -o $@ $^ $(LIBS)

# App build: the runtime alone (no game-derived code); it loads <data dir>/lifted/.../lifted.$(LIB_EXT), built on the user's machine.
$(BUILD)/stw-app: $(APP_OBJS) $(UI_OBJS)
	$(CXX) -g $(EXPORT) -o $@ $^ $(LIBS)

# The translated code as a library (what the app builds on first run; this target is for testing the same path from a checkout).
$(BUILD)/lifted.$(LIB_EXT): $(BUILD)/lifted.c $(BUILD)/ktable.c $(BUILD)/libstubs.c runtime/gametables.c $(RT_HDRS)
	$(CC) $(CFLAGS) -O1 -fPIC $(LIB_LINK) -o $@ $(BUILD)/lifted.c $(BUILD)/ktable.c $(BUILD)/libstubs.c runtime/gametables.c

app: $(BUILD)/stw-app
ifeq ($(PLAT),macos)
	scripts/make_app.sh
endif

# Shader generator check (no game needed): the GLSL made from sample NV2A programs must compile with glslang.
check-shaders:
	tests/check_shaders.sh

.PHONY: help clean prepare app check-shaders
help:
	@echo "scripts/prepare.sh <disc.iso>   generate the sources from your own copy of the game (once)"
	@echo "make                            build build/stw"
	@echo "make app                        build build/stw-app (the runtime without game code; prepares the game on first run)"
	@echo "make clean                      remove build/ (keeps game/ and analysis/)"
prepare:
	@[ -n "$(ISO)" ] || { echo "usage: make prepare ISO=/path/to/disc.iso"; exit 1; }
	scripts/prepare.sh "$(ISO)"
clean:
	rm -rf $(BUILD)
