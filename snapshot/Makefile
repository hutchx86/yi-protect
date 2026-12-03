# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 yi-protect contributors
#
# Build yi_protect_snapshot. Reuses the bridge's ring reader and model_table parser;
# FFmpeg (libavcodec/libavutil) and libjpeg-turbo are supplied by build_sd.sh.
CXX ?= g++
CXXFLAGS ?= -O2 -Wall -std=gnu++14
FLV ?= ../flv_bridge
BUILD_DIR ?= ../../build
FFMPEG_DIR ?= $(BUILD_DIR)/snapshot-deps/ffmpeg-8.1.1
JPEG_DIR ?= $(BUILD_DIR)/snapshot-deps/libjpeg
OBJDIR ?= .
OUT ?= $(OBJDIR)/yi_protect_snapshot

CPPFLAGS += -I$(FLV) -I$(FFMPEG_DIR) -I$(JPEG_DIR)/include
LDLIBS = $(JPEG_DIR)/lib/libjpeg.a \
         $(FFMPEG_DIR)/libavcodec/libavcodec.a $(FFMPEG_DIR)/libavutil/libavutil.a \
         -lpthread -lm

OBJS = $(addprefix $(OBJDIR)/,yi_protect_snapshot.o reader.o models.o)

.PHONY: all clean

all: $(OUT)

$(OUT): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS) $(LDLIBS)

$(OBJDIR)/yi_protect_snapshot.o: yi_protect_snapshot.cpp $(FLV)/bridge.h $(FLV)/FshareReader.h
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -c $< -o $@

$(OBJDIR)/reader.o: $(FLV)/FshareReader.cpp $(FLV)/FshareReader.h $(FLV)/bridge.h
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -c $< -o $@

$(OBJDIR)/models.o: $(FLV)/models.cpp $(FLV)/bridge.h
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(OUT)
