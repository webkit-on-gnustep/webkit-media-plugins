# Copyright (C) 2026 Joseph Maloney
# SPDX-License-Identifier: BSD-2-Clause
#
# Build the media plugins from source with plain GNU make (no GNUstep
# needed). scripts/build.sh runs this, natively (gmake build) or cross (CI);
# you can run it directly too:
#
#   gmake -f plugins.make           build every plugin whose service is
#                                   here, and tests/wkmedia-probe, in OBJ
#   gmake -f plugins.make probe     just tests/wkmedia-probe
#   gmake -f plugins.make clean
#
# Variables:
#   BUILD_PLUGINS="wsdisplay audiod"  build these instead of the ones found
#   OBJ=dir                           where to build (default obj/build)
#   SYSROOT=dir                       look for services' headers under dir
#   CC, CFLAGS, LDFLAGS as usual
#
# The plugins need only include/wkmedia/wkmedia-plugin.h (a copy of the one
# the WebKit engine SDK installs), the C library and their own service.

CC ?= cc
CFLAGS ?= -O2 -g
SYSROOT ?=
PKG_CONFIG ?= pkg-config

PLUGIN_CFLAGS = -fPIC -fvisibility=hidden -Wall -Wextra -Iinclude -pthread
PLUGIN_LDFLAGS = -shared -pthread

OBJ ?= obj/build

# Which plugins this system can have.
have = $(wildcard $(SYSROOT)$(1))
nextbsd := $(call have,/usr/include/WindowServer/WSClient.h)
ifeq ($(origin BUILD_PLUGINS),undefined)
  BUILD_PLUGINS :=
  ifneq ($(nextbsd),)
    BUILD_PLUGINS += wsdisplay
    ifneq ($(call have,/usr/include/sys/soundcard.h),)
      BUILD_PLUGINS += audiod
    endif
  endif
  ifneq ($(call have,/usr/include/CameraClient/CameraClient.h),)
    BUILD_PLUGINS += camerad
  endif
  ifneq ($(shell $(PKG_CONFIG) --exists x11 2>/dev/null && echo yes),)
    BUILD_PLUGINS += x11display
  endif
endif

wsdisplay_LIBS = -lWindowServerClient
camerad_LIBS = -L$(SYSROOT)/usr/lib/system -lCameraClient
audiod_LIBS =
x11display_CFLAGS = $(shell $(PKG_CONFIG) --cflags x11 2>/dev/null) \
	$(if $(shell $(PKG_CONFIG) --exists xext 2>/dev/null && echo yes),-DHAVE_XSHM $(shell $(PKG_CONFIG) --cflags xext))
x11display_LIBS = $(shell $(PKG_CONFIG) --libs x11 2>/dev/null) \
	$(if $(shell $(PKG_CONFIG) --exists xext 2>/dev/null && echo yes),$(shell $(PKG_CONFIG) --libs xext))

BUILT = $(BUILD_PLUGINS:%=$(OBJ)/%.so)

all: $(BUILT) $(OBJ)/wkmedia-probe
	@echo "built: $(if $(strip $(BUILD_PLUGINS)),$(strip $(BUILD_PLUGINS)),nothing (no service of a plugin here))"

probe: $(OBJ)/wkmedia-probe

.SECONDEXPANSION:
$(OBJ)/%.so: plugins/$$*/$$*.c plugins/common.h include/wkmedia/wkmedia-plugin.h | $(OBJ)
	$(CC) $(CFLAGS) $(PLUGIN_CFLAGS) $($*_CFLAGS) $(PLUGIN_LDFLAGS) $(LDFLAGS) -o $@ $< $($*_LIBS)

$(OBJ)/wkmedia-probe: tests/wkmedia-probe.c include/wkmedia/wkmedia-plugin.h | $(OBJ)
	$(CC) $(CFLAGS) -Wall -Wextra -Iinclude -pthread $(LDFLAGS) -o $@ $< $(if $(filter Linux,$(shell uname -s)),$(if $(SYSROOT),,-ldl))

$(OBJ):
	mkdir -p $(OBJ)

clean:
	rm -f $(OBJ)/*.so $(OBJ)/wkmedia-probe

.PHONY: all probe clean
