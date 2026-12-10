# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 yi-protect contributors
#
# Build yi_protect_flv_bridge. The cross-compiler is supplied by build_sd.sh
# (CXX=arm-openwrt-linux-g++); a native build works too for logic testing.
CXX ?= g++
CXXFLAGS ?= -O2 -Wall -std=gnu++14
LDLIBS ?= -lpthread
OBJDIR ?= .
OUT ?= $(OBJDIR)/yi_protect_flv_bridge

# FAAD2 (build dir: include/ + libfaad.a) and OPUS (source dir) for the AAC->Opus
# transcode, set by build_sd.sh; the host `test` target needs neither.
FAAD2 ?=
OPUS  ?=
EXTRA_INC = $(if $(FAAD2),-I$(FAAD2)/include) $(if $(OPUS),-I$(OPUS)/include)
EXTRA_LIB = $(if $(FAAD2),$(FAAD2)/libfaad.a) $(if $(OPUS),$(OPUS)/.libs/libopus.a)

# `override` so these survive a CXXFLAGS=... on the make command line
# (build_sd.sh passes one).
override CXXFLAGS += $(EXTRA_INC)
override LDLIBS += $(EXTRA_LIB) -lm

SRCS = main.cpp FlvPush.cpp hevc_flv.cpp FshareReader.cpp models.cpp
OBJS = $(addprefix $(OBJDIR)/,$(SRCS:.cpp=.o))

.PHONY: all clean test

all: $(OUT)

$(OUT): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS) $(LDLIBS)

$(OBJDIR)/%.o: %.cpp bridge.h FlvPush.h FshareReader.h keyframe.h tsutil.h flvbytes.h hevc_flv.h
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Host-only parser test (synthetic shm ring); always builds/runs native.
test: test_fshare_reader.cpp test_keyframe.cpp test_hevc_flv.cpp hevc_flv.cpp hevc_flv.h flvbytes.h keyframe.h tsutil.h FshareReader.cpp models.cpp
	$(CXX) -O1 -Wall -std=gnu++14 -I. -o test_fshare_reader \
	    test_fshare_reader.cpp FshareReader.cpp models.cpp -lpthread
	./test_fshare_reader
	rm -f test_fshare_reader
	$(CXX) -O1 -Wall -std=gnu++14 -I. -o test_keyframe test_keyframe.cpp
	./test_keyframe
	rm -f test_keyframe
	$(CXX) -O1 -Wall -std=gnu++14 -I. -o test_hevc_flv test_hevc_flv.cpp hevc_flv.cpp
	./test_hevc_flv
	rm -f test_hevc_flv

clean:
	rm -f $(OBJS) $(OUT) test_fshare_reader test_keyframe test_hevc_flv
