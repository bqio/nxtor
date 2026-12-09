BOREALIS_PATH ?= build/borealis
TOPDIR := $(CURDIR)
BOREALIS_MK := $(BOREALIS_PATH)/library/borealis.mk
ifeq ($(wildcard $(BOREALIS_MK)),)
$(error Borealis sources are missing. See README.md)
endif

include $(BOREALIS_MK)

GUI_MAKEFILES := gui.mk $(BOREALIS_MK)
BOREALIS_PATCHED_DIR := $(OUTPUT)/patched
BOREALIS_SCROLL_HEADER := $(BOREALIS_PATCHED_DIR)/borealis/views/scrolling_frame.hpp
BOREALIS_AUDIO_HEADER := $(BOREALIS_PATCHED_DIR)/borealis/core/audio.hpp
GUI_INCLUDES := -I$(BOREALIS_PATCHED_DIR) $(addprefix -I,$(INCLUDES))
# Borealis' NanoVG backend uses std::optional without including its header.
GUI_CXXFLAGS := -std=gnu++17 -O2 -ffunction-sections -include optional $(ARCH) $(CXXFLAGS)
GUI_SOURCES := $(foreach dir,$(SOURCES),$(wildcard $(dir)/*.cpp $(dir)/*.c))
# Use the app's lifecycle, keyboard, and RomFS fonts.
GUI_SOURCES := $(filter-out %/switch_wrapper.c %/swkbd.cpp %/switch_font.cpp,$(GUI_SOURCES))
GUI_OBJECTS := $(patsubst $(BOREALIS_PATH)/library/%,$(OUTPUT)/borealis/%.o,$(GUI_SOURCES))
BOREALIS_TIME_PATCH := patches/borealis-ticking.patch
$(filter %.cpp.o,$(GUI_OBJECTS)): | $(BOREALIS_SCROLL_HEADER) $(BOREALIS_AUDIO_HEADER)

$(BOREALIS_AUDIO_HEADER): $(BOREALIS_PATH)/library/include/borealis/core/audio.hpp patches/borealis-back-sound.patch gui.mk
	@mkdir -p "$(@D)"
	tr -d '\r' < "$<" > "$@"
	git apply --no-index --directory="$(@D)" "patches/borealis-back-sound.patch" || { rm -f "$@"; exit 1; }

$(BOREALIS_SCROLL_HEADER): $(BOREALIS_PATH)/library/include/borealis/views/scrolling_frame.hpp patches/borealis-touch-scroll.patch gui.mk
	@mkdir -p "$(@D)"
	tr -d '\r' < "$<" > "$@"
	git apply --no-index --directory="$(@D)" "patches/borealis-touch-scroll.patch" || { rm -f "$@"; exit 1; }

GUI_ROMFS := $(OUTPUT)/romfs
NROFLAGS += --romfsdir=$(GUI_ROMFS)
SHADER_SOURCE := $(BOREALIS_PATH)/library/lib/extern/nanovg-deko3d/shaders
GUI_SHADERS := $(patsubst $(SHADER_SOURCE)/%.glsl,$(GUI_ROMFS)/shaders/%.dksh,$(wildcard $(SHADER_SOURCE)/*.glsl))
GUI_FONTS := inter/Inter-Switch.ttf inter/LICENSE.txt material/MaterialIcons-Regular.ttf material/LICENSE.txt
GUI_STRINGS := $(patsubst $(BOREALIS_PATH)/resources/%,%,$(wildcard $(BOREALIS_PATH)/resources/i18n/*/brls.json))
GUI_ASSETS := $(GUI_SHADERS) $(addprefix $(GUI_ROMFS)/,$(GUI_FONTS) $(GUI_STRINGS)) \
              $(GUI_ROMFS)/licenses/borealis/LICENSE $(GUI_ROMFS)/licenses/borealis/NOTICE \
              $(GUI_ROMFS)/licenses/zstd/LICENSE \
              $(GUI_ROMFS)/audio/startup.bfwav

$(OUTPUT)/%.o: src/%.cpp $(GUI_MAKEFILES) Makefile | $(BOREALIS_SCROLL_HEADER) $(BOREALIS_AUDIO_HEADER)
	@mkdir -p "$(@D)"
	$(CXX) $(GUI_INCLUDES) $(CPPFLAGS) $(GUI_CXXFLAGS) -Wall -Wextra -Wno-missing-field-initializers -MMD -MP -c "$<" -o "$@"

$(BOREALIS_PATCHED_DIR)/time.cpp: $(BOREALIS_PATH)/library/lib/core/time.cpp $(BOREALIS_TIME_PATCH) gui.mk
	@mkdir -p "$(@D)"
	tr -d '\r' < "$<" > "$@"
	git apply --no-index --directory="$(BOREALIS_PATCHED_DIR)" "$(BOREALIS_TIME_PATCH)" || { rm -f "$@"; exit 1; }

$(OUTPUT)/borealis/lib/core/time.cpp.o: $(BOREALIS_PATCHED_DIR)/time.cpp $(GUI_MAKEFILES)
	@mkdir -p "$(@D)"
	$(CXX) $(GUI_INCLUDES) $(CPPFLAGS) $(GUI_CXXFLAGS) -MMD -MP -c "$<" -o "$@"

$(BOREALIS_PATCHED_DIR)/view.cpp: $(BOREALIS_PATH)/library/lib/core/view.cpp patches/borealis-scroll-highlight.patch gui.mk
	@mkdir -p "$(@D)"
	tr -d '\r' < "$<" > "$@"
	git apply --no-index --directory="$(BOREALIS_PATCHED_DIR)" "patches/borealis-scroll-highlight.patch" || { rm -f "$@"; exit 1; }

$(OUTPUT)/borealis/lib/core/view.cpp.o: $(BOREALIS_PATCHED_DIR)/view.cpp $(GUI_MAKEFILES)
	@mkdir -p "$(@D)"
	$(CXX) $(GUI_INCLUDES) $(CPPFLAGS) $(GUI_CXXFLAGS) -MMD -MP -c "$<" -o "$@"

$(BOREALIS_PATCHED_DIR)/label.cpp: $(BOREALIS_PATH)/library/lib/views/label.cpp patches/borealis-label-ellipsis.patch gui.mk
	@mkdir -p "$(@D)"
	tr -d '\r' < "$<" > "$@"
	git apply --no-index --directory="$(BOREALIS_PATCHED_DIR)" "patches/borealis-label-ellipsis.patch" || { rm -f "$@"; exit 1; }

$(OUTPUT)/borealis/lib/views/label.cpp.o: $(BOREALIS_PATCHED_DIR)/label.cpp $(GUI_MAKEFILES)
	@mkdir -p "$(@D)"
	$(CXX) $(GUI_INCLUDES) $(CPPFLAGS) $(GUI_CXXFLAGS) -MMD -MP -c "$<" -o "$@"

$(BOREALIS_PATCHED_DIR)/switch_audio.cpp: $(BOREALIS_PATH)/library/lib/platforms/switch/switch_audio.cpp patches/borealis-startup-sound.patch gui.mk
	@mkdir -p "$(@D)"
	tr -d '\r' < "$<" > "$@"
	git apply --no-index --directory="$(BOREALIS_PATCHED_DIR)" "patches/borealis-startup-sound.patch" || { rm -f "$@"; exit 1; }

$(OUTPUT)/borealis/lib/platforms/switch/switch_audio.cpp.o: $(BOREALIS_PATCHED_DIR)/switch_audio.cpp $(GUI_MAKEFILES)
	@mkdir -p "$(@D)"
	$(CXX) $(GUI_INCLUDES) $(CPPFLAGS) $(GUI_CXXFLAGS) -MMD -MP -c "$<" -o "$@"

$(GUI_ROMFS)/audio/startup.bfwav: assets/audio/startup.bfwav
	@mkdir -p "$(@D)"
	cp "$<" "$@"

$(OUTPUT)/borealis/%.cpp.o: $(BOREALIS_PATH)/library/%.cpp $(GUI_MAKEFILES)
	@mkdir -p "$(@D)"
	$(CXX) $(GUI_INCLUDES) $(CPPFLAGS) $(GUI_CXXFLAGS) -MMD -MP -c "$<" -o "$@"

$(OUTPUT)/borealis/%.c.o: $(BOREALIS_PATH)/library/%.c $(GUI_MAKEFILES)
	@mkdir -p "$(@D)"
	$(CC) $(GUI_INCLUDES) $(CPPFLAGS) -std=gnu17 $(filter-out -std=c17,$(CFLAGS)) -MMD -MP -c "$<" -o "$@"

$(GUI_ROMFS)/shaders/%_vsh.dksh: $(SHADER_SOURCE)/%_vsh.glsl
	@mkdir -p "$(@D)"
	uam -s vert -o "$@" "$<"

$(GUI_ROMFS)/shaders/%_fsh.dksh: $(SHADER_SOURCE)/%_fsh.glsl
	@mkdir -p "$(@D)"
	uam -s frag -o "$@" "$<"

$(GUI_ROMFS)/licenses/borealis/%: $(BOREALIS_PATH)/%
	@mkdir -p "$(@D)"
	cp "$<" "$@"

$(GUI_ROMFS)/licenses/zstd/LICENSE: $(PORTLIBS)/licenses/switch-libzstd/LICENSE
	@mkdir -p "$(@D)"
	cp "$<" "$@"

$(GUI_ROMFS)/%: $(BOREALIS_PATH)/resources/%
	@mkdir -p "$(@D)"
	cp "$<" "$@"
