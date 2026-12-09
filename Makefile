.DEFAULT_GOAL := all

ifeq ($(strip $(DEVKITPRO)),)
$(error Set DEVKITPRO or open the devkitPro shell)
endif

APP_TITLE := nxtor
APP_AUTHOR := bqio
APP_VERSION := 1.2.0
include $(DEVKITPRO)/libnx/switch_rules

OUTPUT := build/nxtor
DIST   := dist/nxtor
TARGET := $(OUTPUT)/nxtor
DIST_TARGET := $(DIST)/nxtor
ARCH := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS := -std=c17 -Wall -Wextra -O2 -ffunction-sections $(ARCH)
CPPFLAGS := -D__SWITCH__ -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L \
            -Isrc -I$(LIBNX)/include -I$(PORTLIBS)/include
LDFLAGS := -specs=$(LIBNX)/switch.specs $(ARCH) -L$(PORTLIBS)/lib -L$(LIBNX)/lib
APP_ICON := assets/icon.jpg
NROFLAGS = --icon=$(APP_ICON) --nacp=$(TARGET).nacp
LIBS := -lcurl -lz -lzstd -lnx

SOURCE_DIRS := $(wildcard src/*/)
APP_SOURCES := $(foreach dir,$(SOURCE_DIRS),$(wildcard $(dir)*.c $(dir)*.cpp))
APP_OBJECTS := $(addprefix $(OUTPUT)/,$(addsuffix .o,$(basename $(patsubst src/%,%,$(APP_SOURCES)))))

include gui.mk

OBJECTS := $(APP_OBJECTS) $(GUI_OBJECTS)

CATALOG_INPUTS := $(addprefix $(DIST)/,$(wildcard nxtor.json settings.json))

.PHONY: all dist print-version
all: dist
dist: $(DIST_TARGET).nro $(CATALOG_INPUTS)

print-version:
	@printf '%s\n' '$(APP_VERSION)'

$(DIST):
	mkdir -p "$@"

$(DIST)/nxtor.json $(DIST)/settings.json: $(DIST)/%.json: %.json | $(DIST)
	cp "$<" "$@"

$(DIST_TARGET).nro: $(TARGET).nro | $(DIST)
	cp "$<" "$@"

$(TARGET).nro: $(TARGET).elf $(TARGET).nacp $(APP_ICON) $(GUI_ASSETS)
$(TARGET).nacp: Makefile | $(OUTPUT)

# Refresh the timestamp whenever new code is linked into the NRO.
ABOUT_OBJECT := $(OUTPUT)/ui/about_screen.o
$(ABOUT_OBJECT): private CPPFLAGS += -DNXTOR_TITLE='"$(APP_TITLE)"' -DNXTOR_AUTHOR='"$(APP_AUTHOR)"' \
                                    -DNXTOR_VERSION='"$(APP_VERSION)"' \
                                    -DNXTOR_BUILD_TIME="\"$$(date -u '+%Y-%m-%d %H:%M UTC')\""
$(ABOUT_OBJECT): $(filter-out $(ABOUT_OBJECT),$(OBJECTS))

$(TARGET).elf: $(OBJECTS) Makefile $(GUI_MAKEFILES)
	$(CXX) $(LDFLAGS) -o "$@" $(OBJECTS) $(LIBS)

$(OUTPUT)/%.o: src/%.c Makefile
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c "$<" -o "$@"

$(OUTPUT):
	mkdir -p "$@"

-include $(OBJECTS:.o=.d)
