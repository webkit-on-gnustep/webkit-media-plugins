# Copyright (C) 2026 Joseph Maloney
# SPDX-License-Identifier: BSD-2-Clause
#
# Build this system's media plugins for WebKit and install them into a
# GNUstep domain's Library/WebKit/Plugins, where WebKit.framework looks.
#
#   gmake                 build every plugin whose service is here, in obj/
#   gmake install         install them (into the domain GNUstep.sh selects:
#                         LOCAL unless GNUSTEP_INSTALLATION_DOMAIN says)
#   gmake uninstall       remove what install put there
#   gmake check           list the built plugins' devices (tests/wkmedia-probe)
#
# Variables:
#   PLUGINS="wsdisplay audiod"  build these instead of the ones found
#   PLUGINS_DIR=dir             install here instead of the domain's
#                               Library/WebKit/Plugins
#   PLUGINS_ARCH_DIR=dir        install into Library/WebKit/Plugins/<dir>
#                               (e.g. x86_64-freebsd), for domains holding
#                               plugins for each architecture
#   SYSROOT=dir                 look for services' headers under dir
#   CC, CFLAGS, LDFLAGS, DESTDIR as usual
#
# The plugins need only include/wkmedia/wkmedia-plugin.h (a copy of the one
# the WebKit engine SDK installs), the C library and their own service.

CC ?= cc
CFLAGS ?= -O2 -g
SYSROOT ?=
PKG_CONFIG ?= pkg-config

PLUGIN_CFLAGS = -fPIC -fvisibility=hidden -Wall -Wextra -Iinclude -pthread
PLUGIN_LDFLAGS = -shared -pthread

OBJ = obj

# Which plugins this system can have.
have = $(wildcard $(SYSROOT)$(1))
nextbsd := $(call have,/usr/include/WindowServer/WSClient.h)
ifeq ($(origin PLUGINS),undefined)
  PLUGINS :=
  ifneq ($(nextbsd),)
    PLUGINS += wsdisplay
    ifneq ($(call have,/usr/include/sys/soundcard.h),)
      PLUGINS += audiod
    endif
  endif
  ifneq ($(call have,/usr/include/CameraClient/CameraClient.h),)
    PLUGINS += camerad
  endif
  ifneq ($(shell $(PKG_CONFIG) --exists x11 2>/dev/null && echo yes),)
    PLUGINS += x11display
  endif
endif

wsdisplay_LIBS = -lWindowServerClient
camerad_LIBS = -L$(SYSROOT)/usr/lib/system -lCameraClient
audiod_LIBS =
x11display_CFLAGS = $(shell $(PKG_CONFIG) --cflags x11 2>/dev/null) \
	$(if $(shell $(PKG_CONFIG) --exists xext 2>/dev/null && echo yes),-DHAVE_XSHM $(shell $(PKG_CONFIG) --cflags xext))
x11display_LIBS = $(shell $(PKG_CONFIG) --libs x11 2>/dev/null) \
	$(if $(shell $(PKG_CONFIG) --exists xext 2>/dev/null && echo yes),$(shell $(PKG_CONFIG) --libs xext))

BUILT = $(PLUGINS:%=$(OBJ)/%.so)

all: $(BUILT) $(OBJ)/wkmedia-probe
	@echo "built: $(if $(PLUGINS),$(PLUGINS),nothing (no service of a plugin here))"


.SECONDEXPANSION:
$(OBJ)/%.so: plugins/$$*/$$*.c plugins/common.h include/wkmedia/wkmedia-plugin.h | $(OBJ)
	$(CC) $(CFLAGS) $(PLUGIN_CFLAGS) $($*_CFLAGS) $(PLUGIN_LDFLAGS) $(LDFLAGS) -o $@ $< $($*_LIBS)

$(OBJ)/wkmedia-probe: tests/wkmedia-probe.c include/wkmedia/wkmedia-plugin.h | $(OBJ)
	$(CC) $(CFLAGS) -Wall -Wextra -Iinclude -pthread $(LDFLAGS) -o $@ $< $(if $(filter Linux,$(shell uname -s)),-ldl)

$(OBJ):
	mkdir -p $(OBJ)

check: all
	$(OBJ)/wkmedia-probe $(BUILT)

# Where to install: PLUGINS_DIR, or the GNUstep domain's Library.
ifeq ($(PLUGINS_DIR),)
  GNUSTEP_INSTALLATION_DOMAIN ?= LOCAL
  domain_library := $(shell gnustep-config --variable=GNUSTEP_$(GNUSTEP_INSTALLATION_DOMAIN)_LIBRARY 2>/dev/null)
  ifneq ($(domain_library),)
    PLUGINS_DIR = $(domain_library)/WebKit/Plugins$(if $(PLUGINS_ARCH_DIR),/$(PLUGINS_ARCH_DIR))
  endif
endif

install: all
	@test -n "$(PLUGINS_DIR)" || { echo "GNUstep isn't set up in this shell: source GNUstep.sh, or give PLUGINS_DIR"; exit 1; }
	mkdir -p "$(DESTDIR)$(PLUGINS_DIR)"
	for p in $(PLUGINS); do cp "$(OBJ)/$$p.so" "$(DESTDIR)$(PLUGINS_DIR)/$$p.so.new" && \
	  mv "$(DESTDIR)$(PLUGINS_DIR)/$$p.so.new" "$(DESTDIR)$(PLUGINS_DIR)/$$p.so"; done

uninstall:
	@test -n "$(PLUGINS_DIR)" || { echo "GNUstep isn't set up in this shell: source GNUstep.sh, or give PLUGINS_DIR"; exit 1; }
	for p in wsdisplay camerad audiod x11display; do rm -f "$(DESTDIR)$(PLUGINS_DIR)/$$p.so"; done

clean:
	rm -f $(OBJ)/*.so $(OBJ)/wkmedia-probe

.PHONY: all check install uninstall clean
