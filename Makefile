#
# Makefile for a Video Disk Recorder plugin
#
# $Id$

# The official name of this plugin.
# This name will be used in the '-P...' option of VDR to load the plugin.
# By default the main source file also carries this name.

PLUGIN = web

### The version number of this plugin (taken from the main source file):

VERSION = $(shell grep 'static const char \*VERSION *=' $(PLUGIN).h | awk '{ print $$6 }' | sed -e 's/[";]//g')

# Debug configuration
# Save all OSD images in /tmp with filenname osd_image_*.qoi
# But be warned: Many images will be created if activated.
DEBUG_SAVE_OSD_IMAGE ?= 0

# Debug logging
DEBUG_THRIFTCLIENT ?= 0

# Enable fast image scaling by Output device
# Needs a VDR patch and a patch for the desired output device
ENABLE_FAST_SCALE ?= 0

mINI_DIR = thirdparty/mINI-0.9.14

### The directory environment:

# Use package data if installed...otherwise assume we're under the VDR source directory:
PKG_CONFIG ?= pkg-config
PKGCFG = $(if $(VDRDIR),$(shell $(PKG_CONFIG) --variable=$(1) $(VDRDIR)/vdr.pc),$(shell PKG_CONFIG_PATH="$$PKG_CONFIG_PATH:../../.." $(PKG_CONFIG) --variable=$(1) vdr))
LIBDIR = $(call PKGCFG,libdir)
LOCDIR = $(call PKGCFG,locdir)
PLGCFG = $(call PKGCFG,plgcfg)
#
TMPDIR ?= /tmp

### The compiler options:

export CFLAGS   = $(call PKGCFG,cflags)
export CXXFLAGS = $(call PKGCFG,cxxflags)

# c++ version
CXXFLAGS += -std=c++17 -Wno-overloaded-virtual

# graphicsmagick
CXXFLAGS += $(shell pkg-config --cflags GraphicsMagick++)
LIBS += $(shell pkg-config --libs GraphicsMagick++)

# thrift
ifeq ($(USE_THRIFT_PKGCONFIG),1)
CXXFLAGS += $(shell pkg-config --cflags thrift) -fPIC
LIBS += $(shell pkg-config --libs thrift)
# Thrift 0.24 uses TOutput::instance(); older distro headers expose GlobalOutput.
THRIFT_HAS_INSTANCE := $(shell printf '%s\n' '#include <string>' '#include <thrift/TOutput.h>' 'void probe() { (void)apache::thrift::TOutput::instance(); }' | $(CXX) $(shell pkg-config --cflags thrift) -std=c++17 -x c++ -fsyntax-only - >/dev/null 2>&1 && echo yes)
ifeq ($(THRIFT_HAS_INSTANCE),)
THRIFT_HAS_GLOBAL := $(shell printf '%s\n' '#include <string>' '#include <thrift/TOutput.h>' 'void probe() { (void)apache::thrift::GlobalOutput; }' | $(CXX) $(shell pkg-config --cflags thrift) -std=c++17 -x c++ -fsyntax-only - >/dev/null 2>&1 && echo yes)
ifeq ($(THRIFT_HAS_GLOBAL),)
$(error Unsupported system Thrift output API)
endif
CXXFLAGS += -DVDRWEB_THRIFT_GLOBAL_OUTPUT
endif
else
CXXFLAGS += -Ithrift-install/install/include -fPIC
LIBS += -Lthrift-install/install/lib -lthrift
endif

### The version number of VDR's plugin API:

APIVERSION = $(call PKGCFG,apiversion)

### Allow user defined options to overwrite defaults:

-include $(PLGCFG)

### The name of the distribution archive:

ARCHIVE = $(PLUGIN)-$(VERSION)
PACKAGE = vdr-$(ARCHIVE)
VDRSUITE_HBBTV_DISCOVERY_TEST = /tmp/test_vdrsuite_hbbtv_discovery_service
VDRSUITE_HBBTV_RUNTIME_TEST = /tmp/test_vdrsuite_hbbtv_runtime_service
VDRSUITE_HBBTV_PRESENTATION_TEST = /tmp/test_vdrsuite_hbbtv_presentation_service
VDRSUITE_HBBTV_MEDIA_TEST = /tmp/test_vdrsuite_hbbtv_media_service

### The name of the shared object file:

SOFILE = libvdr-$(PLUGIN).so

### Includes and Defines (add further entries here):
ifeq ($(DEBUG_SAVE_OSD_IMAGE),1)
CONFIG += -DDEBUG_SAVE_OSD_IMAGE
endif

ifeq ($(DEBUG_THRIFTCLIENT),1)
CONFIG += -DDEBUG_THRIFTCLIENT
endif

ifeq ($(ENABLE_FAST_SCALE),1)
CONFIG += -DENABLE_FAST_SCALE
endif

CONFIG += -DVDRLOG

INCLUDES += -I. -I$(mINI_DIR)/src/mini -Ithrift-services/src-gen -Ithrift-services/src-client

DEFINES += -DPLUGIN_NAME_I18N='"$(PLUGIN)"' $(CONFIG)

### The object files (add further files here):

OBJS = $(PLUGIN).o webosdpage.o qoi_impl.o service/vdrsuite_hbbtv_presentation_service.o service/vdrsuite_hbbtv_media_service.o status.o ait.o videocontrol.o backtrace.o hbbtvhint.o streamevent.o setup.o downloadmenu.o recordings.o \
	   thrift-services/src-gen/CommonService.o thrift-services/src-gen/common_types.o \
	   thrift-services/src-gen/VdrPluginWeb.o thrift-services/src-gen/pluginweb_types.o \
	   thrift-services/src-gen/CefBrowser.o thrift-services/src-gen/cefbrowser_types.o \
	   thrift-services/src-gen/RemoteTranscoder.o thrift-services/src-gen/remotetranscoder_types.o \
	   thrift-services/src-client/BrowserClient.o thrift-services/src-client/TranscoderClient.o

### The main target:

all: $(SOFILE) i18n

### Implicit rules:

%.o: %.c
	@echo CC $@
	$(Q)$(CXX) $(CXXFLAGS) -c $(DEFINES) $(INCLUDES) -o $@ $<

%.o: %.cpp
	@echo CC $@
	$(Q)$(CXX) $(CXXFLAGS) -c $(DEFINES) $(INCLUDES) -o $@ $<

### Dependencies:

MAKEDEP = $(CXX) -MM -MG
DEPFILE = .dependencies
$(DEPFILE): Makefile
	@$(MAKEDEP) $(CXXFLAGS) $(DEFINES) $(INCLUDES) $(OBJS:%.o=%.cpp) > $@

-include $(DEPFILE)

### Internationalization (I18N):

PODIR     = po
I18Npo    = $(wildcard $(PODIR)/*.po)
I18Nmo    = $(addsuffix .mo, $(foreach file, $(I18Npo), $(basename $(file))))
I18Nmsgs  = $(addprefix $(DESTDIR)$(LOCDIR)/, $(addsuffix /LC_MESSAGES/vdr-$(PLUGIN).mo, $(notdir $(foreach file, $(I18Npo), $(basename $(file))))))
I18Npot   = $(PODIR)/$(PLUGIN).pot

%.mo: %.po
	@echo MO $@
	$(Q)msgfmt -c -o $@ $<

$(I18Npot): $(wildcard *.cpp)
	@echo GT $@
	$(Q)xgettext -C -cTRANSLATORS --no-wrap --no-location -k -ktr -ktrNOOP --package-name=vdr-$(PLUGIN) --package-version=$(VERSION) --msgid-bugs-address='<see README>' -o $@ `ls $^`

%.po: $(I18Npot)
	@echo PO $@
	$(Q)msgmerge -U --no-wrap --no-location --backup=none -q -N $@ $<
	@touch $@

$(I18Nmsgs): $(DESTDIR)$(LOCDIR)/%/LC_MESSAGES/vdr-$(PLUGIN).mo: $(PODIR)/%.mo
	install -D -m644 $< $@

.PHONY: i18n test-vdrsuite-hbbtv-discovery test-vdrsuite-hbbtv-runtime test-vdrsuite-hbbtv-presentation test-vdrsuite-hbbtv-media test-vdrsuite-hbbtv-provider-surface test-vdrsuite-cefbrowser-zdf-static test-vdrsuite-hbbtv-video-input-lifecycle test-vdrsuite-hbbtv
i18n: $(I18Nmo) $(I18Npot)

install-i18n: $(I18Nmsgs)

### Targets:


test-vdrsuite-hbbtv-discovery:
	$(CXX) -std=c++17 -Wall -Wextra -pedantic -I. \
		tests/test_vdrsuite_hbbtv_discovery_service.cpp \
		-pthread -o $(VDRSUITE_HBBTV_DISCOVERY_TEST)
	$(VDRSUITE_HBBTV_DISCOVERY_TEST)
	rm -f $(VDRSUITE_HBBTV_DISCOVERY_TEST)

test-vdrsuite-hbbtv-runtime:
	$(CXX) -std=c++17 -Wall -Wextra -pedantic -I. \
		tests/test_vdrsuite_hbbtv_runtime_service.cpp \
		-pthread -o $(VDRSUITE_HBBTV_RUNTIME_TEST)
	$(VDRSUITE_HBBTV_RUNTIME_TEST)
	rm -f $(VDRSUITE_HBBTV_RUNTIME_TEST)

test-vdrsuite-hbbtv-presentation:
	$(CXX) -std=c++17 -Wall -Wextra -pedantic -I. \
		tests/test_vdrsuite_hbbtv_presentation_service.cpp \
		service/vdrsuite_hbbtv_presentation_service.cpp qoi_impl.cpp \
		-pthread -o $(VDRSUITE_HBBTV_PRESENTATION_TEST)
	$(VDRSUITE_HBBTV_PRESENTATION_TEST)
	rm -f $(VDRSUITE_HBBTV_PRESENTATION_TEST)

test-vdrsuite-hbbtv-media:
	$(CXX) -std=c++17 -Wall -Wextra -pedantic -I. \
		tests/test_vdrsuite_hbbtv_media_service.cpp \
		service/vdrsuite_hbbtv_media_service.cpp \
		-pthread -o $(VDRSUITE_HBBTV_MEDIA_TEST)
	$(VDRSUITE_HBBTV_MEDIA_TEST)
	rm -f $(VDRSUITE_HBBTV_MEDIA_TEST)

test-vdrsuite-hbbtv-provider-surface:
	python3 tests/check_vdrsuite_hbbtv_runtime_provider_surface.py

test-vdrsuite-cefbrowser-zdf-static:
	python3 tests/test_cefbrowser_process_detection.py
	python3 tests/test_cefbrowser_zdf_static_override.py

test-vdrsuite-hbbtv-video-input-lifecycle:
	python3 tests/test_hbbtv_video_input_lifecycle.py

test-vdrsuite-hbbtv-frame-transport:
	python3 tests/test_hbbtv_frame_transport.py

.PHONY: test-vdrsuite-hbbtv-frame-transport
test-vdrsuite-hbbtv: test-vdrsuite-hbbtv-frame-transport test-vdrsuite-hbbtv-video-input-lifecycle test-vdrsuite-hbbtv-discovery test-vdrsuite-hbbtv-runtime test-vdrsuite-hbbtv-presentation test-vdrsuite-hbbtv-media test-vdrsuite-hbbtv-provider-surface test-vdrsuite-cefbrowser-zdf-static

$(SOFILE): $(OBJS)
	@echo LD $@
	$(Q)$(CXX) $(CXXFLAGS) -shared $(OBJS) $(LDFLAGS) $(LIBS) -o $@

compile-thrift-service:
	cd thrift-services && ../thrift-install/install/bin/thrift --gen cpp -out src-gen common.thrift
	cd thrift-services && ../thrift-install/install/bin/thrift --gen cpp -out src-gen pluginweb.thrift
	cd thrift-services && ../thrift-install/install/bin/thrift --gen cpp -out src-gen cefbrowser.thrift
	cd thrift-services && ../thrift-install/install/bin/thrift --gen cpp -out src-gen remotetranscoder.thrift

install-lib: $(SOFILE)
	install -D $^ $(DESTDIR)$(LIBDIR)/$^.$(APIVERSION)

install: install-lib install-i18n

dist: $(I18Npo) clean
	@-rm -rf $(TMPDIR)/$(ARCHIVE)
	@mkdir $(TMPDIR)/$(ARCHIVE)
	@cp -a * $(TMPDIR)/$(ARCHIVE)
	@tar czf $(PACKAGE).tgz -C $(TMPDIR) $(ARCHIVE)
	@-rm -rf $(TMPDIR)/$(ARCHIVE)
	@echo Distribution package created as $(PACKAGE).tgz

clean:
	@-rm -f $(PODIR)/*.mo
	@-rm -f $(OBJS) $(DEPFILE) $(VDRSUITE_HBBTV_DISCOVERY_TEST) $(VDRSUITE_HBBTV_RUNTIME_TEST) $(VDRSUITE_HBBTV_PRESENTATION_TEST) $(VDRSUITE_HBBTV_MEDIA_TEST) *.so *.tgz core* *~
