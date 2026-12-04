# SPDX-License-Identifier: MIT
# OpenPenOS AI Daemon (openpen-aid) & CLI (openpen-ai) Makefile
#
# Usage:
#   make                # Cross-compile for RK3562 aarch64 (Debian Bookworm sysroot)
#   make TARGET=host    # Compile native x86_64 host binaries for local testing

TARGET ?= aarch64
TOPDIR := $(abspath ../..)
AI_SDK_ROOT := $(TOPDIR)/build/ai-sdk

ifeq ($(TARGET),host)
  CC       := gcc
  CXX      := g++
  HOST_OCV_CFLAGS := $(shell pkg-config --cflags opencv4 2>/dev/null)
  HOST_OCV_LIBS   := $(shell pkg-config --libs opencv4 2>/dev/null)
  ifneq ($(strip $(HOST_OCV_LIBS)),)
    OCV_CXXFLAGS := -DOPENPEN_USE_OPENCV=1 $(HOST_OCV_CFLAGS)
    OCV_LIBS     := $(HOST_OCV_LIBS)
  else
    OCV_CXXFLAGS :=
    OCV_LIBS     :=
  endif
  SYS_CXXFLAGS := $(OCV_CXXFLAGS)
  SYS_LDFLAGS  :=
  SHERPA_DIR := $(AI_SDK_ROOT)/x86_64/sherpa_onnx
  OUTDIR   := $(TOPDIR)/build/openpen-aid-host
  RPATH_FLAGS := -Wl,-rpath,$(SHERPA_DIR)/lib -Wl,-rpath,/usr/lib/openpen-ai
else
  CC       := aarch64-linux-gnu-gcc
  CXX      := aarch64-linux-gnu-g++
  SYSROOT  := $(TOPDIR)/build/bookworm-sysroot
  MULTIARCH := aarch64-linux-gnu
  GVER     := $(shell $(CXX) -dumpfullversion)
  GCC_INC  := $(shell $(CC) -print-file-name=include)
  OCV_LIBS := -lopencv_video -lopencv_calib3d -lopencv_features2d -lopencv_flann -lopencv_imgproc -lopencv_core
  SYS_CXXFLAGS := -nostdinc -nostdinc++ -D_GLIBCXX_USE_CXX11_ABI=1 -DOPENPEN_USE_OPENCV=1 \
                  -isystem /usr/aarch64-linux-gnu/include/c++/$(GVER) \
                  -isystem /usr/aarch64-linux-gnu/include/c++/$(GVER)/$(MULTIARCH) \
                  -isystem $(GCC_INC) \
                  -isystem $(SYSROOT)/usr/include/opencv4 \
                  -isystem $(SYSROOT)/usr/include/$(MULTIARCH) \
                  -isystem $(SYSROOT)/usr/include
  SYS_LDFLAGS  := -B$(SYSROOT)/usr/lib/$(MULTIARCH) \
                  -L$(SYSROOT)/usr/lib/$(MULTIARCH) \
                  -L$(SYSROOT)/lib/$(MULTIARCH) \
                  -Wl,-rpath-link,$(SYSROOT)/usr/lib/$(MULTIARCH):$(SYSROOT)/lib/$(MULTIARCH):$(SYSROOT)/usr/lib/$(MULTIARCH)/blas:$(SYSROOT)/usr/lib/$(MULTIARCH)/lapack
  SHERPA_DIR := $(AI_SDK_ROOT)/aarch64/sherpa_onnx
  OUTDIR   := $(TOPDIR)/build/openpen-aid-aarch64
  RPATH_FLAGS := -Wl,-rpath,/usr/lib/openpen-ai
endif

ORT_INC := $(AI_SDK_ROOT)/ort-headers

CXXFLAGS := -std=c++17 -O2 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
            -Iinclude \
            -I$(ORT_INC) \
            -I$(SHERPA_DIR)/include \
            $(SYS_CXXFLAGS)

DAEMON_SRCS := src/main.cpp \
               src/image_utils.cpp \
               src/ocr_engine.cpp \
               src/scan_stitcher.cpp \
               src/asr_engine.cpp \
               src/model_manager.cpp

CLI_SRCS := cli/openpen_ai_cli.cpp

DAEMON_LIBS := $(SYS_LDFLAGS) \
               -L$(SHERPA_DIR)/lib \
               -lsherpa-onnx-c-api \
               -lonnxruntime \
               $(OCV_LIBS) \
               -lasound \
               -lpng \
               -ljpeg \
               -lpthread \
               -ldl \
               -lm \
               $(RPATH_FLAGS)

CLI_LIBS := $(SYS_LDFLAGS) -lpthread

DAEMON_BIN := $(OUTDIR)/openpen-aid
CLI_BIN    := $(OUTDIR)/openpen-ai

.PHONY: all clean

all: $(DAEMON_BIN) $(CLI_BIN)

$(DAEMON_BIN): $(DAEMON_SRCS) include/openpen_ai/common.h
	@mkdir -p $(OUTDIR)
	$(CXX) $(CXXFLAGS) $(DAEMON_SRCS) -o $@ $(DAEMON_LIBS)

$(CLI_BIN): $(CLI_SRCS) include/openpen_ai/common.h
	@mkdir -p $(OUTDIR)
	$(CXX) $(CXXFLAGS) $(CLI_SRCS) -o $@ $(CLI_LIBS)

clean:
	rm -rf $(OUTDIR)
