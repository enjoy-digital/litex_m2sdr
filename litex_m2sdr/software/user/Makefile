PREFIX ?= /usr/local
SCAN_UI_DIR := scan_ui
THIRD_PARTY_DIR := third_party
SCAN_CIMGUI_DIR := $(THIRD_PARTY_DIR)/cimgui
M2SDR_VERSION := 1.1.0
# Commit the tools are built from, printed by `<tool> --version` (-dirty: tracked local edits).
M2SDR_GIT_REVISION := $(shell r=$$(git rev-parse HEAD 2>/dev/null) && \
	{ git diff --quiet HEAD -- || r=$$r-dirty; echo $$r; } || echo unknown)

# Backend selection: USE_RUNTIME (default), USE_LITEPCIE, USE_LITEETH, or USE_LITEUSB.
# USE_RUNTIME builds one binary set that can open pcie:, eth: (and usb:) devices.
INTERFACE ?= USE_RUNTIME

# LiteUSB (USB3 through an SFP-to-USB3 adapter): built when libusb-1.0 is available
# (required with INTERFACE=USE_LITEUSB), LITEUSB=0 disables it.
LIBUSB_CFLAGS := $(shell pkg-config --cflags libusb-1.0 2>/dev/null)
LIBUSB_LIBS   := $(shell pkg-config --libs libusb-1.0 2>/dev/null)
HAVE_LIBUSB   := $(shell pkg-config --exists libusb-1.0 2>/dev/null && echo 1 || echo 0)
LITEUSB       ?= $(HAVE_LIBUSB)

ifeq ($(INTERFACE),USE_RUNTIME)
  TRANSPORT_CFLAGS := -DUSE_LITEPCIE -DUSE_LITEETH -DM2SDR_DEFAULT_TRANSPORT_LITEPCIE
else ifeq ($(INTERFACE),USE_LITEPCIE)
  TRANSPORT_CFLAGS := -DUSE_LITEPCIE -DUSE_LITEETH -DM2SDR_DEFAULT_TRANSPORT_LITEPCIE
else ifeq ($(INTERFACE),USE_LITEETH)
  TRANSPORT_CFLAGS := -DUSE_LITEPCIE -DUSE_LITEETH -DM2SDR_DEFAULT_TRANSPORT_LITEETH
else ifeq ($(INTERFACE),USE_LITEUSB)
  TRANSPORT_CFLAGS := -DUSE_LITEPCIE -DUSE_LITEETH -DM2SDR_DEFAULT_TRANSPORT_LITEUSB
  ifneq ($(HAVE_LIBUSB),1)
    $(error INTERFACE=USE_LITEUSB requires libusb-1.0 (pkg-config libusb-1.0))
  endif
  LITEUSB := 1
else
  $(error INTERFACE must be USE_RUNTIME, USE_LITEPCIE, USE_LITEETH, or USE_LITEUSB)
endif

ifeq ($(LITEUSB),1)
  TRANSPORT_CFLAGS += -DUSE_LITEUSB $(LIBUSB_CFLAGS)
  TRANSPORT_LIBS   := $(LIBUSB_LIBS)
else
  TRANSPORT_LIBS   :=
endif

# RDMA (RoCEv2) sample streams of the Ethernet boards: built when libibverbs is available
# (rdma-core, package libibverbs-dev), RDMA=0 disables them.
HAVE_IBVERBS := $(shell pkg-config --exists libibverbs 2>/dev/null && echo 1 || echo 0)
RDMA ?= $(HAVE_IBVERBS)
ifeq ($(RDMA),1)
  ifneq ($(HAVE_IBVERBS),1)
    $(error RDMA=1 requires libibverbs (pkg-config libibverbs, package rdma-core/libibverbs-dev))
  endif
  RDMA_LIBS        := $(shell pkg-config --libs libibverbs)
  TRANSPORT_CFLAGS += -DUSE_LITEETH_RDMA $(shell pkg-config --cflags libibverbs)
  TRANSPORT_LIBS   += $(RDMA_LIBS)
endif

CFLAGS  = -O3 -Wall -g -I. -I../kernel -Ilibliteeth -Iliblitepcie -Ilibliteusb -Ilibm2sdr -Iad9361 -I$(SCAN_UI_DIR) -I$(THIRD_PARTY_DIR) -MMD -fPIC
CFLAGS += $(TRANSPORT_CFLAGS)
CFLAGS += $(EXTRA_CFLAGS)
CXXFLAGS = $(CFLAGS) -I$(SCAN_CIMGUI_DIR) -I$(SCAN_CIMGUI_DIR)/imgui -I$(SCAN_CIMGUI_DIR)/imgui/backends -DCIMGUI_USE_SDL2 -DCIMGUI_USE_OPENGL3
SDL2_CFLAGS := $(shell pkg-config --cflags sdl2 2>/dev/null)
SDL2_LIBS   := $(shell pkg-config --libs sdl2 2>/dev/null)
HAVE_SDL2   := $(shell pkg-config --exists sdl2 2>/dev/null && echo 1 || echo 0)
PNG_CFLAGS  := $(shell pkg-config --cflags libpng 2>/dev/null)
PNG_LIBS    := $(shell pkg-config --libs libpng 2>/dev/null)
HAVE_PNG    := $(shell pkg-config --exists libpng 2>/dev/null && echo 1 || echo 0)
HAVE_CIMGUI := $(shell test -f $(SCAN_CIMGUI_DIR)/cimgui.h && test -f $(SCAN_CIMGUI_DIR)/imgui/imgui.cpp && echo 1 || echo 0)
SNDFILE_CFLAGS    := $(shell pkg-config --cflags sndfile 2>/dev/null)
SNDFILE_LIBS      := $(shell pkg-config --libs sndfile 2>/dev/null || echo -lsndfile)
SAMPLERATE_CFLAGS := $(shell pkg-config --cflags samplerate 2>/dev/null)
SAMPLERATE_LIBS   := $(shell pkg-config --libs samplerate 2>/dev/null || echo -lsamplerate)
HAVE_SNDFILE      := $(shell pkg-config --exists sndfile 2>/dev/null && echo 1 || echo 0)
HAVE_SAMPLERATE   := $(shell pkg-config --exists samplerate 2>/dev/null && echo 1 || echo 0)
LDFLAGS = -g
LDFLAGS += $(EXTRA_LDFLAGS)
SANITIZER_FLAGS := $(sort $(filter -fsanitize=% -fno-sanitize-recover=%,$(CFLAGS) $(CXXFLAGS) $(LDFLAGS)))
LDFLAGS += $(SANITIZER_FLAGS)
LINK_CFLAGS := $(filter-out -MMD,$(CFLAGS))
LINK_CXXFLAGS := $(filter-out -MMD,$(CXXFLAGS))
BUILD_FLAGS_FILE := .build-flags
BUILD_FLAGS_CONTENT := BUILD_FLAGS_SCHEMA=2\nINTERFACE=$(INTERFACE)\nLITEUSB=$(LITEUSB)\nRDMA=$(RDMA)\nCFLAGS=$(CFLAGS)\nCXXFLAGS=$(CXXFLAGS)\nLDFLAGS=$(LDFLAGS)
CC      = $(CROSS_COMPILE)gcc
CXX     = $(CROSS_COMPILE)g++
AR      = ar
.DEFAULT_GOAL := all
FORCE:
.PHONY: FORCE all core-tools core-tests examples test-libm2sdr test-sigmf test-sigmf-smoke test-sigmf-cli test-sata-cli test-sata-hostio test-host-queue test-analyzer test-analyzer-spectrum test-fm clean install install_dev check analyze-libm2sdr

ALL_BINARIES := m2sdr_util m2sdr_rf m2sdr_gpio m2sdr_rdma_test m2sdr_play m2sdr_record m2sdr_sigmf m2sdr_sata \
                m2sdr_gen m2sdr_fm_tx m2sdr_fm_rx m2sdr_check m2sdr_scan m2sdr_cal m2sdr_analyzer

# Which core binaries to build per interface.
ifneq ($(filter $(INTERFACE),USE_LITEETH USE_LITEUSB),)
  CORE_BINARIES := m2sdr_util m2sdr_rf m2sdr_gpio m2sdr_gen m2sdr_play m2sdr_record m2sdr_sigmf m2sdr_sata m2sdr_cal m2sdr_analyzer
else ifneq ($(filter $(INTERFACE),USE_RUNTIME USE_LITEPCIE),)
  CORE_BINARIES := m2sdr_util m2sdr_rf m2sdr_gen m2sdr_play m2sdr_record m2sdr_sigmf m2sdr_gpio m2sdr_sata m2sdr_cal m2sdr_analyzer
endif

BINARIES := $(CORE_BINARIES)

ifeq ($(RDMA),1)
  BINARIES += m2sdr_rdma_test
endif

ifeq ($(and $(filter 1,$(HAVE_SNDFILE)),$(filter 1,$(HAVE_SAMPLERATE))),1)
  BINARIES += m2sdr_fm_tx m2sdr_fm_rx
  FM_BINARIES := m2sdr_fm_tx m2sdr_fm_rx
else
  ifneq ($(HAVE_SNDFILE),1)
    $(warning sndfile pkg-config metadata not found; skipping FM audio tools)
  endif
  ifneq ($(HAVE_SAMPLERATE),1)
    $(warning samplerate pkg-config metadata not found; skipping FM audio tools)
  endif
endif

ifeq ($(and $(filter 1,$(HAVE_SDL2)),$(filter 1,$(HAVE_CIMGUI))),1)
  BINARIES += m2sdr_check
  ifeq ($(HAVE_PNG),1)
    BINARIES += m2sdr_scan
  else
    $(warning libpng pkg-config metadata not found; skipping m2sdr_scan)
  endif
else
  ifneq ($(HAVE_SDL2),1)
    $(warning SDL2 not found; skipping SDL2-based tools)
  endif
  ifneq ($(HAVE_CIMGUI),1)
    $(warning cimgui sources not found in software/user/third_party/cimgui (git submodule update --init --recursive); skipping SDL2-based tools)
  endif
endif

LIBM2SDR_SONAME = libm2sdr.so.1
LIBM2SDR_STATIC = libm2sdr/libm2sdr.a
LIBM2SDR_SHARED = libm2sdr/$(LIBM2SDR_SONAME) libm2sdr/libm2sdr.so
PROGS    = $(BINARIES) $(LIBM2SDR_STATIC) $(LIBM2SDR_SHARED)
EXAMPLES = ../../doc/libm2sdr/example_sync_rx ../../doc/libm2sdr/example_sync_tx \
           ../../doc/libm2sdr/example_tone_tx ../../doc/libm2sdr/example_rx_n
TEST_PROGS = tests/test_libm2sdr tests/test_m2sdr_sigmf tests/test_sigmf_capture_smoke tests/test_sigmf_cli tests/test_m2sdr_sata_cli tests/test_m2sdr_sata_hostio tests/test_m2sdr_host_queue tests/test_m2sdr_flash tests/test_m2sdr_ad9361_spi tests/test_m2sdr_rf_abort tests/test_si5351_trim tests/test_liteeth_udp_frame_sync tests/test_liteeth_udp_port tests/test_m2sdr_cal tests/test_m2sdr_analysis tests/test_m2sdr_fm
TEST_PROGS += tests/test_m2sdr_analysis_monitoring
TEST_PROGS += tests/test_m2sdr_analysis_timing
TEST_PROGS += tests/test_liteeth_read_tag

LIBM2SDR_OBJS = \
	libm2sdr/m2sdr_si5351_i2c.o \
	libm2sdr/m2sdr_ad9361_spi.o \
	libm2sdr/m2sdr_flash.o \
	libm2sdr/m2sdr_device.o \
	libm2sdr/m2sdr_stream.o \
	libm2sdr/m2sdr_tx_timed.o \
	libm2sdr/m2sdr_eth_flow.o \
	libm2sdr/m2sdr_mwaitx.o \
	libm2sdr/m2sdr_rf.o \
	libm2sdr/m2sdr_rfic.o \
	libm2sdr/m2sdr_sata.o \
	libm2sdr/m2sdr_utils.o \
	libm2sdr/m2sdr_json.o \
	libm2sdr/m2sdr_sigmf.o \
	libm2sdr/m2sdr_cal.o \
	libm2sdr/m2sdr_cal_dsp.o \
	libm2sdr/m2sdr_fm.o \
	libm2sdr/m2sdr_fft.o \
	libm2sdr/m2sdr_analysis_spectrum.o \
	libm2sdr/m2sdr_analysis_pn.o \
	libm2sdr/m2sdr_analysis_demod.o \
	libm2sdr/m2sdr_lte_seq.o \
	libm2sdr/m2sdr_analysis_lte.o \
	libm2sdr/m2sdr_analysis_dvbt.o \
	libm2sdr/m2sdr_analysis_dab.o \
	libm2sdr/m2sdr_analysis_dvbt2.o \
	libm2sdr/m2sdr_analysis_fm.o \
	libm2sdr/m2sdr_analysis_pulse.o libm2sdr/m2sdr_analysis_emc.o \
	libm2sdr/m2sdr_resample.o \
	libm2sdr/m2sdr_analysis_nr.o \
	libm2sdr/m2sdr_analysis_gsm.o \
	libm2sdr/m2sdr_analysis_tetra.o \
	libm2sdr/m2sdr_analysis_adsb.o \
	libm2sdr/m2sdr_analysis_lora.o \
	libm2sdr/m2sdr_analysis_wifi.o \
	libm2sdr/m2sdr_analysis_adev.o libm2sdr/m2sdr_analysis_gnss.o \
	libm2sdr/m2sdr_analysis_coherence.o \
	libm2sdr/m2sdr_analysis_df.o \
	libm2sdr/m2sdr_analysis_mimo.o \
	libm2sdr/m2sdr_analysis_lab.o libm2sdr/m2sdr_analysis_sweep.o libm2sdr/m2sdr_analysis_compression.o libm2sdr/m2sdr_analysis_imd.o libm2sdr/m2sdr_analysis_amam.o \
	libm2sdr/m2sdr_hal_litepcie.o \
	libm2sdr/m2sdr_hal_liteeth.o \
	liblitepcie/litepcie_dma.o \
	liblitepcie/litepcie_helpers.o \
	libliteeth/etherbone.o \
	libliteeth/liteeth_udp.o \
	ad9361/ad9361.o \
	ad9361/ad9361_api.o \
	ad9361/ad9361_conv.o \
	ad9361/util.o

# Support code of the utilities (command line, host queue, SATA capture volumes): private,
# in the static library only. The shared library and the installed headers leave it out.
LIBM2SDR_TOOL_OBJS = \
	libm2sdr/m2sdr_cli.o \
	libm2sdr/m2sdr_tool.o \
	libm2sdr/m2sdr_host_queue.o \
	libm2sdr/m2sdr_sata_lowlevel.o \
	libm2sdr/m2sdr_sata_hostio.o \
	libm2sdr/m2sdr_sata_capture_volume.o \
	libm2sdr/m2sdr_sata_sigmf.o

ifeq ($(LITEUSB),1)
LITEUSB_OBJS = \
	libliteusb/liteusb.o \
	libliteusb/liteusb_stream.o
LIBM2SDR_OBJS += libm2sdr/m2sdr_hal_liteusb.o $(LITEUSB_OBJS)
endif
ifeq ($(RDMA),1)
LIBM2SDR_OBJS += libliteeth/liteeth_rdma.o
endif

M2SDR_IMGUI_SRCS := \
	$(SCAN_CIMGUI_DIR)/cimgui.cpp \
	$(SCAN_CIMGUI_DIR)/imgui/imgui.cpp \
	$(SCAN_CIMGUI_DIR)/imgui/imgui_draw.cpp \
	$(SCAN_CIMGUI_DIR)/imgui/imgui_demo.cpp \
	$(SCAN_CIMGUI_DIR)/imgui/imgui_tables.cpp \
	$(SCAN_CIMGUI_DIR)/imgui/imgui_widgets.cpp \
	$(SCAN_CIMGUI_DIR)/imgui/backends/imgui_impl_sdl2.cpp \
	$(SCAN_CIMGUI_DIR)/imgui/backends/imgui_impl_opengl3.cpp \
	$(SCAN_UI_DIR)/imgui_sdl_gl3_bridge.cpp
M2SDR_IMGUI_OBJS := $(M2SDR_IMGUI_SRCS:.cpp=.o)

all: $(PROGS)
TEST_PROGS += tests/test_m2sdr_eth_flow
TEST_PROGS += tests/test_m2sdr_analysis_dvbt2
TEST_PROGS += tests/test_m2sdr_analysis_fm
TEST_PROGS += tests/test_m2sdr_analysis_cellular
TEST_PROGS += tests/test_m2sdr_analysis_wireless
TEST_PROGS += tests/test_m2sdr_analysis_dual
TEST_PROGS += tests/test_m2sdr_analysis_lab
TEST_PROGS += tests/test_m2sdr_gen
TEST_PROGS += tests/test_m2sdr_gen_scalar

core-tools: $(CORE_BINARIES) $(LIBM2SDR_STATIC) $(LIBM2SDR_SHARED)
core-tests: core-tools test-libm2sdr test-sigmf test-sigmf-smoke test-sigmf-cli test-sata-cli test-sata-hostio test-host-queue test-liteeth-udp test-analyzer test-fm

examples: $(LIBM2SDR_STATIC) $(EXAMPLES)
test-libm2sdr: $(TEST_PROGS)
	LD_LIBRARY_PATH=libm2sdr:$${LD_LIBRARY_PATH} ./tests/test_libm2sdr
	./tests/test_m2sdr_eth_flow
	./tests/test_m2sdr_flash
	./tests/test_m2sdr_ad9361_spi
	./tests/test_m2sdr_rf_abort
	./tests/test_si5351_trim
	./tests/test_m2sdr_cal
	./tests/test_m2sdr_fm
	./tests/test_m2sdr_gen
	./tests/test_m2sdr_gen_scalar
	./tests/test_m2sdr_gen --streams > tests/gen_streams.txt
	./tests/test_m2sdr_gen_scalar --streams > tests/gen_streams_scalar.txt
	cmp tests/gen_streams.txt tests/gen_streams_scalar.txt
	./tests/test_m2sdr_analysis
	./tests/test_m2sdr_analysis_dvbt2
	./tests/test_m2sdr_analysis_fm
	./tests/test_m2sdr_analysis_monitoring
	./tests/test_m2sdr_analysis_cellular
	./tests/test_m2sdr_analysis_wireless
	./tests/test_m2sdr_analysis_timing
	./tests/test_m2sdr_analysis_dual
	./tests/test_m2sdr_analysis_lab

# Report mode of m2sdr_analyzer on capture files of known content: the spectrum here, and one
# target per mode in its analyzer/mode_xxx.mk, declared there with its own recipe as
#   test-analyzer: test-analyzer-xxx
#   test-analyzer-xxx: m2sdr_analyzer tests/test_m2sdr_analysis
# (see analyzer/mode_lte.mk), so that adding a mode does not edit a shared recipe.
test-analyzer: test-analyzer-spectrum
test-analyzer-spectrum: m2sdr_analyzer tests/test_m2sdr_analysis
	./tests/test_m2sdr_analysis --write tests/analysis_capture.sc16
	./m2sdr_analyzer --report --json --file tests/analysis_capture.sc16 --nchannels 1 --sample-rate 1e6 \
		--freq 100e6 --fft-len 4096 --window flattop --channel-bw 100e3 --channel-offset -200e3 \
		> tests/analysis_capture.json
	./tests/test_m2sdr_analysis --check tests/analysis_capture.json

include $(sort $(wildcard analyzer/*.mk))

test-sigmf: tests/test_m2sdr_sigmf
	./tests/test_m2sdr_sigmf

test-sigmf-smoke: tests/test_sigmf_capture_smoke
	./tests/test_sigmf_capture_smoke

test-sigmf-cli: tests/test_sigmf_cli m2sdr_sigmf
	./tests/test_sigmf_cli

test-sata-cli: tests/test_m2sdr_sata_cli m2sdr_sata
	./tests/test_m2sdr_sata_cli

test-sata-hostio: tests/test_m2sdr_sata_hostio
	./tests/test_m2sdr_sata_hostio

test-host-queue: tests/test_m2sdr_host_queue
	./tests/test_m2sdr_host_queue

test-liteeth-udp: tests/test_liteeth_udp_frame_sync tests/test_liteeth_udp_port tests/test_liteeth_read_tag
	./tests/test_liteeth_udp_frame_sync
	./tests/test_liteeth_udp_port
	./tests/test_liteeth_read_tag

# With --tools, the round trip also goes through m2sdr_fm_tx and m2sdr_fm_rx, when they are built.
test-fm: tests/test_m2sdr_fm $(FM_BINARIES)
	./tests/test_m2sdr_fm $(if $(FM_BINARIES),--tools)

tests/test_libm2sdr: $(LIBM2SDR_STATIC) tests/test_libm2sdr.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_libm2sdr.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_sigmf: $(LIBM2SDR_STATIC) tests/test_m2sdr_sigmf.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_sigmf.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_sigmf_capture_smoke: $(LIBM2SDR_STATIC) tests/test_sigmf_capture_smoke.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_sigmf_capture_smoke.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_sigmf_cli: tests/test_sigmf_cli.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_sigmf_cli.o -lm

tests/test_m2sdr_sata_cli: tests/test_m2sdr_sata_cli.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_sata_cli.o -lm

tests/test_m2sdr_sata_hostio: tests/test_m2sdr_sata_hostio.o libm2sdr/m2sdr_sata_hostio.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_sata_hostio.o libm2sdr/m2sdr_sata_hostio.o -lm

tests/test_m2sdr_eth_flow: tests/test_m2sdr_eth_flow.o libm2sdr/m2sdr_eth_flow.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_eth_flow.o libm2sdr/m2sdr_eth_flow.o -lm

# The test provides the eb_*() functions.
tests/test_m2sdr_flash: tests/test_m2sdr_flash.o libm2sdr/m2sdr_flash.o $(LITEUSB_OBJS) | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_flash.o libm2sdr/m2sdr_flash.o $(LITEUSB_OBJS) $(TRANSPORT_LIBS)

# The test provides the eb_*() functions.
tests/test_m2sdr_ad9361_spi: tests/test_m2sdr_ad9361_spi.o libm2sdr/m2sdr_ad9361_spi.o $(LITEUSB_OBJS) | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_ad9361_spi.o libm2sdr/m2sdr_ad9361_spi.o $(LITEUSB_OBJS) $(TRANSPORT_LIBS)

# The test provides the AD9361 driver and the rest of libm2sdr that m2sdr_rf.c calls.
tests/test_m2sdr_rf_abort: tests/test_m2sdr_rf_abort.o libm2sdr/m2sdr_rf.o libm2sdr/m2sdr_rfic.o $(LITEUSB_OBJS) | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_rf_abort.o libm2sdr/m2sdr_rf.o libm2sdr/m2sdr_rfic.o -lm $(LITEUSB_OBJS) $(TRANSPORT_LIBS)

# The test provides the eb_*() functions.
tests/test_si5351_trim: tests/test_si5351_trim.o libm2sdr/m2sdr_si5351_i2c.o $(LITEUSB_OBJS) | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_si5351_trim.o libm2sdr/m2sdr_si5351_i2c.o -lm $(LITEUSB_OBJS) $(TRANSPORT_LIBS)

tests/test_liteeth_udp_frame_sync: tests/test_liteeth_udp_frame_sync.o libliteeth/liteeth_udp.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_liteeth_udp_frame_sync.o libliteeth/liteeth_udp.o

tests/test_liteeth_udp_port: tests/test_liteeth_udp_port.o libliteeth/liteeth_udp.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_liteeth_udp_port.o libliteeth/liteeth_udp.o

tests/test_liteeth_read_tag: tests/test_liteeth_read_tag.o libliteeth/etherbone.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_liteeth_read_tag.o libliteeth/etherbone.o $(PTHREAD_LIBS)

tests/test_m2sdr_host_queue: tests/test_m2sdr_host_queue.o libm2sdr/m2sdr_host_queue.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_host_queue.o libm2sdr/m2sdr_host_queue.o $(PTHREAD_LIBS)

analyze-libm2sdr:
	cppcheck --enable=warning,style,performance,portability --error-exitcode=1 \
		--suppress=constParameter \
		--suppress=constParameterCallback \
		--suppress=constParameterPointer \
		--suppress=variableScope \
		--suppress=unreadVariable \
		--suppress=badBitmaskCheck \
		-I../kernel -Ilibliteeth -Iliblitepcie -Ilibm2sdr -Iad9361 \
		libm2sdr

../../doc/libm2sdr/example_sync_rx: ../../doc/libm2sdr/example_sync_rx.c $(LIBM2SDR_STATIC) | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ $< -I../kernel -Ilibm2sdr $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

../../doc/libm2sdr/example_sync_tx: ../../doc/libm2sdr/example_sync_tx.c $(LIBM2SDR_STATIC) | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ $< -I../kernel -Ilibm2sdr $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

../../doc/libm2sdr/example_tone_tx: ../../doc/libm2sdr/example_tone_tx.c $(LIBM2SDR_STATIC) | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ $< -I../kernel -Ilibm2sdr $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

../../doc/libm2sdr/example_rx_n: ../../doc/libm2sdr/example_rx_n.c $(LIBM2SDR_STATIC) | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ $< -I../kernel -Ilibm2sdr $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

# --- Libraries ---

liblitepcie/liblitepcie.a: $(BUILD_FLAGS_FILE) liblitepcie/litepcie_dma.o liblitepcie/litepcie_helpers.o
	$(AR) rcs $@ liblitepcie/litepcie_dma.o liblitepcie/litepcie_helpers.o
	ranlib $@


libliteeth/libliteeth.a: $(BUILD_FLAGS_FILE) libliteeth/etherbone.o libliteeth/liteeth_udp.o
	$(AR) rcs $@ libliteeth/etherbone.o libliteeth/liteeth_udp.o
	ranlib $@

libm2sdr/libm2sdr.a: $(BUILD_FLAGS_FILE) $(LIBM2SDR_OBJS) $(LIBM2SDR_TOOL_OBJS)
	rm -f $@
	$(AR) rcs $@ $(LIBM2SDR_OBJS) $(LIBM2SDR_TOOL_OBJS)
	ranlib $@

libm2sdr/$(LIBM2SDR_SONAME): $(BUILD_FLAGS_FILE) $(LIBM2SDR_OBJS)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -shared -Wl,-soname,$(LIBM2SDR_SONAME) -Wl,-Bsymbolic -o $@ $(LIBM2SDR_OBJS) $(TRANSPORT_LIBS)

libm2sdr/libm2sdr.so: libm2sdr/$(LIBM2SDR_SONAME)
	ln -sf $(LIBM2SDR_SONAME) $@

ad9361/libad9361_m2sdr.a: $(BUILD_FLAGS_FILE) ad9361/ad9361_api.o ad9361/ad9361_conv.o ad9361/ad9361.o ad9361/util.o
	$(AR) rcs $@ ad9361/ad9361_api.o ad9361/ad9361_conv.o ad9361/ad9361.o ad9361/util.o
	ranlib $@

# --- Binaries ---

M2SDR_LINK_LIBS := $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)
PTHREAD_LIBS := -pthread

m2sdr_util: $(LIBM2SDR_STATIC) m2sdr_util.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_util.o $(M2SDR_LINK_LIBS)

m2sdr_rf: $(LIBM2SDR_STATIC) m2sdr_rf.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_rf.o $(M2SDR_LINK_LIBS)

m2sdr_cal: $(LIBM2SDR_STATIC) m2sdr_cal.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_cal.o $(M2SDR_LINK_LIBS)

# m2sdr_analyzer always has its report mode; its window needs SDL2 and cimgui. Its code is in
# analyzer/, besides main and the command line.
# analyzer/mode_*.c: one file per mode, all built.
M2SDR_ANALYZER_CORE_OBJS := m2sdr_analyzer.o analyzer/an_source.o analyzer/an_core.o \
                            $(patsubst %.c,%.o,$(sort $(wildcard analyzer/mode_*.c)))
ifeq ($(and $(filter 1,$(HAVE_SDL2)),$(filter 1,$(HAVE_CIMGUI))),1)
M2SDR_ANALYZER_CFLAGS := -DM2SDR_ANALYZER_GUI -I. $(SDL2_CFLAGS)
M2SDR_ANALYZER_OBJS   := analyzer/an_gui.o analyzer/an_trend.o $(SCAN_UI_DIR)/m2sdr_plot.o $(M2SDR_IMGUI_OBJS)
M2SDR_ANALYZER_LIBS   := $(SDL2_LIBS) -lGL -ldl -lstdc++
endif

m2sdr_analyzer.o: m2sdr_analyzer.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(M2SDR_ANALYZER_CFLAGS) -o $@ $<

analyzer/%.o: analyzer/%.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(M2SDR_ANALYZER_CFLAGS) -o $@ $<

$(SCAN_UI_DIR)/m2sdr_plot.o: $(SCAN_UI_DIR)/m2sdr_plot.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) -I. -o $@ $<

m2sdr_analyzer: $(LIBM2SDR_STATIC) $(M2SDR_ANALYZER_CORE_OBJS) $(M2SDR_ANALYZER_OBJS)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ $(M2SDR_ANALYZER_CORE_OBJS) $(M2SDR_ANALYZER_OBJS) $(M2SDR_LINK_LIBS) $(M2SDR_ANALYZER_LIBS) -pthread

tests/test_m2sdr_analysis: $(LIBM2SDR_STATIC) tests/test_m2sdr_analysis.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_analysis.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_analysis_dvbt2: $(LIBM2SDR_STATIC) tests/test_m2sdr_analysis_dvbt2.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_analysis_dvbt2.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_analysis_fm: $(LIBM2SDR_STATIC) tests/test_m2sdr_analysis_fm.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_analysis_fm.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_analysis_monitoring: $(LIBM2SDR_STATIC) tests/test_m2sdr_analysis_monitoring.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_analysis_monitoring.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_analysis_cellular: $(LIBM2SDR_STATIC) tests/test_m2sdr_analysis_cellular.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_analysis_cellular.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_analysis_wireless: $(LIBM2SDR_STATIC) tests/test_m2sdr_analysis_wireless.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_analysis_wireless.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_analysis_timing: $(LIBM2SDR_STATIC) tests/test_m2sdr_analysis_timing.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_analysis_timing.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_analysis_dual: $(LIBM2SDR_STATIC) tests/test_m2sdr_analysis_dual.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_analysis_dual.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_analysis_lab: $(LIBM2SDR_STATIC) tests/test_m2sdr_analysis_lab.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_analysis_lab.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_cal: $(LIBM2SDR_STATIC) tests/test_m2sdr_cal.o $(THIRD_PARTY_DIR)/kissfft/kiss_fft.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_cal.o $(THIRD_PARTY_DIR)/kissfft/kiss_fft.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

tests/test_m2sdr_fm: $(LIBM2SDR_STATIC) tests/test_m2sdr_fm.o | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_fm.o $(LIBM2SDR_STATIC) -lm $(TRANSPORT_LIBS)

# m2sdr_gen makes its OFDM symbols four at a time with kiss_fft in its SIMD mode (an FFT per SSE
# lane, each with the operations of the scalar one) where the compiler has SSE2: m2sdr_gen.c
# then defines USE_SIMD for kiss_fft.h, and is linked with kiss_fft.c built the same way.
#
# The generator and its FFT are built without contraction of a product and a sum into one
# fused operation (FMA): the compiler does it or not depending on how the code is written and
# on the target (-march, or the default of the distribution), and it changes the last bit.
# Without it the samples are the same on every build, which the tests of the generator check.
M2SDR_GEN_SSE2 := $(shell echo | $(CC) $(EXTRA_CFLAGS) -dM -E - 2>/dev/null | grep -c "define __SSE2__ ")
M2SDR_GEN_CFLAGS := -ffp-contract=off
M2SDR_GEN_KISS_FFT := $(THIRD_PARTY_DIR)/kissfft/kiss_fft_gen.o
M2SDR_GEN_KISS_FFT_SCALAR := $(THIRD_PARTY_DIR)/kissfft/kiss_fft_gen_scalar.o
ifeq ($(M2SDR_GEN_SSE2),1)
M2SDR_GEN_KISS_FFT_CFLAGS := -DUSE_SIMD
endif

$(M2SDR_GEN_KISS_FFT): $(THIRD_PARTY_DIR)/kissfft/kiss_fft.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(M2SDR_GEN_CFLAGS) $(M2SDR_GEN_KISS_FFT_CFLAGS) -o $@ $<

$(M2SDR_GEN_KISS_FFT_SCALAR): $(THIRD_PARTY_DIR)/kissfft/kiss_fft.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(M2SDR_GEN_CFLAGS) -o $@ $<

m2sdr_gen.o tests/test_m2sdr_gen.o: CFLAGS += $(M2SDR_GEN_CFLAGS)

# The generator of m2sdr_gen.c, included by its test.
tests/test_m2sdr_gen.o: m2sdr_gen.c
tests/test_m2sdr_gen: $(LIBM2SDR_STATIC) tests/test_m2sdr_gen.o $(M2SDR_GEN_KISS_FFT) | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_gen.o $(M2SDR_GEN_KISS_FFT) $(M2SDR_LINK_LIBS)

# The same test without the SSE2 code of the generator, with the scalar kiss_fft: its QAM and
# OFDM samples are compared with the ones of the build above.
tests/test_m2sdr_gen_scalar.o: tests/test_m2sdr_gen.c m2sdr_gen.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(PNG_CFLAGS) $(M2SDR_GEN_CFLAGS) -DM2SDR_GEN_NO_SIMD -o $@ $<
tests/test_m2sdr_gen_scalar: $(LIBM2SDR_STATIC) tests/test_m2sdr_gen_scalar.o $(M2SDR_GEN_KISS_FFT_SCALAR) | $(BUILD_FLAGS_FILE)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ tests/test_m2sdr_gen_scalar.o $(M2SDR_GEN_KISS_FFT_SCALAR) $(M2SDR_LINK_LIBS)

m2sdr_play: $(LIBM2SDR_STATIC) m2sdr_play.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_play.o $(M2SDR_LINK_LIBS) $(PTHREAD_LIBS)

m2sdr_record: $(LIBM2SDR_STATIC) m2sdr_record.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_record.o $(M2SDR_LINK_LIBS) $(PTHREAD_LIBS)

m2sdr_sigmf: $(LIBM2SDR_STATIC) m2sdr_sigmf.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_sigmf.o $(M2SDR_LINK_LIBS)

m2sdr_gpio: $(LIBM2SDR_STATIC) m2sdr_gpio.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_gpio.o $(M2SDR_LINK_LIBS)

m2sdr_rdma_test: $(LIBM2SDR_STATIC) m2sdr_rdma_test.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_rdma_test.o $(M2SDR_LINK_LIBS)

m2sdr_sata: $(LIBM2SDR_STATIC) m2sdr_sata.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_sata.o $(M2SDR_LINK_LIBS)

ifeq ($(HAVE_SDL2),1)
m2sdr_check: $(LIBM2SDR_STATIC) $(THIRD_PARTY_DIR)/kissfft/kiss_fft.o m2sdr_check.o $(M2SDR_IMGUI_OBJS)
	$(CXX) $(LINK_CXXFLAGS) $(LDFLAGS) -o $@ $(THIRD_PARTY_DIR)/kissfft/kiss_fft.o m2sdr_check.o $(M2SDR_IMGUI_OBJS) $(M2SDR_LINK_LIBS) $(SDL2_LIBS) -lGL -ldl -pthread -lstdc++
endif

m2sdr_fm_tx: $(LIBM2SDR_STATIC) m2sdr_fm_tx.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_fm_tx.o $(M2SDR_LINK_LIBS) $(SNDFILE_LIBS) $(SAMPLERATE_LIBS)

m2sdr_fm_rx: $(LIBM2SDR_STATIC) m2sdr_fm_rx.o
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_fm_rx.o $(M2SDR_LINK_LIBS) $(SAMPLERATE_LIBS)

m2sdr_fm_tx.o: m2sdr_fm_tx.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(SNDFILE_CFLAGS) $(SAMPLERATE_CFLAGS) -o $@ $<

m2sdr_fm_rx.o: m2sdr_fm_rx.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(SNDFILE_CFLAGS) $(SAMPLERATE_CFLAGS) -o $@ $<

# Streaming/test tools.
m2sdr_gen: $(LIBM2SDR_STATIC) m2sdr_gen.o $(M2SDR_GEN_KISS_FFT)
	$(CC) $(LINK_CFLAGS) $(LDFLAGS) -o $@ m2sdr_gen.o $(M2SDR_GEN_KISS_FFT) $(M2SDR_LINK_LIBS)

M2SDR_SCAN_SRCS := m2sdr_scan.c $(THIRD_PARTY_DIR)/kissfft/kiss_fft.c
M2SDR_SCAN_OBJS := $(M2SDR_SCAN_SRCS:.c=.o)

m2sdr_scan: $(LIBM2SDR_STATIC) $(M2SDR_SCAN_OBJS) $(M2SDR_IMGUI_OBJS)
	$(CXX) $(LINK_CXXFLAGS) $(LDFLAGS) -o $@ $(M2SDR_SCAN_OBJS) $(M2SDR_IMGUI_OBJS) $(M2SDR_LINK_LIBS) $(SDL2_LIBS) $(PNG_LIBS) -lGL -ldl -pthread -lstdc++

clean:
	rm -f $(PROGS) $(ALL_BINARIES) *.o *.a *.d *~
	rm -f $(EXAMPLES)
	rm -f .build-flags .build-flags-* m2sdr_revision.h
	rm -f liblitepcie/*.a liblitepcie/*.o liblitepcie/*.d
	rm -f libm2sdr/*.a libm2sdr/*.o libm2sdr/*.d
	rm -f tests/*.o tests/*.d $(TEST_PROGS) tests/analysis_capture.* tests/analysis_capture_lte.*
	rm -f libliteeth/*.a libliteeth/*.o libliteeth/*.d
	rm -f libliteusb/*.o libliteusb/*.d
	rm -f ad9361/*.o ad9361/*.d ad9361/*~
	rm -f $(THIRD_PARTY_DIR)/kissfft/*.o $(THIRD_PARTY_DIR)/kissfft/*.d
	rm -f $(SCAN_UI_DIR)/*.o $(SCAN_UI_DIR)/*.d
	rm -f analyzer/*.o analyzer/*.d
	rm -f $(SCAN_CIMGUI_DIR)/*.o $(SCAN_CIMGUI_DIR)/*.d
	rm -f $(SCAN_CIMGUI_DIR)/imgui/*.o $(SCAN_CIMGUI_DIR)/imgui/*.d
	rm -f $(SCAN_CIMGUI_DIR)/imgui/backends/*.o $(SCAN_CIMGUI_DIR)/imgui/backends/*.d

# --- Compile rules ---

$(BUILD_FLAGS_FILE): FORCE
	@printf '%b\n' "$(BUILD_FLAGS_CONTENT)" > $@.tmp
	@if ! cmp -s $@.tmp $@ 2>/dev/null; then \
		rm -f $(ALL_BINARIES); \
		rm -f *.o *.a *.d; \
		rm -f liblitepcie/*.a liblitepcie/*.o liblitepcie/*.d; \
		rm -f libm2sdr/*.a libm2sdr/*.o libm2sdr/*.d; \
		rm -f tests/*.o tests/*.d $(TEST_PROGS); \
		rm -f libliteeth/*.a libliteeth/*.o libliteeth/*.d; \
		rm -f libliteusb/*.o libliteusb/*.d; \
		rm -f ad9361/*.o ad9361/*.d; \
		rm -f $(THIRD_PARTY_DIR)/kissfft/*.o $(THIRD_PARTY_DIR)/kissfft/*.d; \
		rm -f $(SCAN_UI_DIR)/*.o $(SCAN_UI_DIR)/*.d; \
		rm -f analyzer/*.o analyzer/*.d; \
		rm -f $(SCAN_CIMGUI_DIR)/*.o $(SCAN_CIMGUI_DIR)/*.d; \
		rm -f $(SCAN_CIMGUI_DIR)/imgui/*.o $(SCAN_CIMGUI_DIR)/imgui/*.d; \
		rm -f $(SCAN_CIMGUI_DIR)/imgui/backends/*.o $(SCAN_CIMGUI_DIR)/imgui/backends/*.d; \
		mv $@.tmp $@; \
	else \
		rm -f $@.tmp; \
	fi

# Rewritten only when the revision changes, so unchanged builds stay incremental.
m2sdr_revision.h: FORCE
	@printf '#define M2SDR_VERSION "%s"\n#define M2SDR_GIT_REVISION "%s"\n' '$(M2SDR_VERSION)' '$(M2SDR_GIT_REVISION)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi

libm2sdr/m2sdr_cli.o: m2sdr_revision.h

%.o: %.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(PNG_CFLAGS) -o $@ $<

liblitepcie/%.o: liblitepcie/%.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(PNG_CFLAGS) -o $@ $<

tests/%.o: tests/%.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(PNG_CFLAGS) -o $@ $<

libliteusb/%.o: libliteusb/%.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(PNG_CFLAGS) -o $@ $<

libm2sdr/%.o: libm2sdr/%.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(PNG_CFLAGS) -o $@ $<

# The signal processing of libm2sdr works on finite samples: complex products and divisions without
# the NaN and infinity handling of C99 Annex G (__mulsc3, __divsc3), which costs more than the
# products themselves. On the command line: GCC ignores it as a pragma of the file. Only with a
# compiler that has the flag (clang 14 has not).
CX_LIMITED_RANGE := $(shell $(CC) -fcx-limited-range -x c -c /dev/null -o /dev/null 2>/dev/null && echo -fcx-limited-range)
libm2sdr/m2sdr_analysis_%.o libm2sdr/m2sdr_fm.o libm2sdr/m2sdr_resample.o: CFLAGS += $(CX_LIMITED_RANGE)

ad9361/%.o: ad9361/%.c $(BUILD_FLAGS_FILE)
	$(CC) -c $(CFLAGS) $(PNG_CFLAGS) -o $@ $<

%.o: %.cpp $(BUILD_FLAGS_FILE)
	$(CXX) -c $(CXXFLAGS) $(SDL2_CFLAGS) -o $@ $<

install: $(BINARIES)
	install -d $(PREFIX)/bin
	$(foreach bin,$(BINARIES), \
		install -D -m 755 $(bin) $(PREFIX)/bin; \
	)

install_dev: $(LIBM2SDR_STATIC) $(LIBM2SDR_SHARED)
	install -d $(PREFIX)/lib
	$(foreach lib,$^, \
		install -D -m 755 $(lib) $(PREFIX)/lib; \
	)
	ln -sf $(LIBM2SDR_SONAME) $(PREFIX)/lib/libm2sdr.so
	install -d $(PREFIX)/lib/pkgconfig
	sed -e "s|^prefix=.*|prefix=$(PREFIX)|" libm2sdr/m2sdr.pc > $(PREFIX)/lib/pkgconfig/m2sdr.pc
	chmod 644 $(PREFIX)/lib/pkgconfig/m2sdr.pc
	install -d $(PREFIX)/lib/cmake/m2sdr
	sed -e "s|@M2SDR_VERSION@|$(M2SDR_VERSION)|g" libm2sdr/m2sdrConfig.cmake.in > $(PREFIX)/lib/cmake/m2sdr/m2sdrConfig.cmake
	sed -e "s|@M2SDR_VERSION@|$(M2SDR_VERSION)|g" libm2sdr/m2sdrConfigVersion.cmake.in > $(PREFIX)/lib/cmake/m2sdr/m2sdrConfigVersion.cmake
	chmod 644 $(PREFIX)/lib/cmake/m2sdr/m2sdrConfig.cmake $(PREFIX)/lib/cmake/m2sdr/m2sdrConfigVersion.cmake
	install -d $(PREFIX)/include/litex_m2sdr
	install -d $(PREFIX)/include/litex_m2sdr/kernel
	cp -f ../kernel/*.h $(PREFIX)/include/litex_m2sdr/kernel
	install -d $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_rfic.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_sigmf.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_cal.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_fm.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_analysis.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_analysis_fm.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_analysis_monitoring.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_analysis_cellular.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_analysis_timing.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_analysis_dual.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -m 644 libm2sdr/m2sdr_analysis_lab.h $(PREFIX)/include/litex_m2sdr/libm2sdr
	install -d $(PREFIX)/share/litex_m2sdr/examples
	@for ex in example_sync_rx example_sync_tx example_tone_tx example_rx_n; do \
		if [ -f ../../doc/libm2sdr/$$ex.c ]; then \
			install -m 644 ../../doc/libm2sdr/$$ex.c $(PREFIX)/share/litex_m2sdr/examples; \
		else \
			echo "Skipping missing example: $$ex.c"; \
		fi; \
	done

check:
	$(MAKE) clean all
	$(MAKE) examples
	cmake -S ../soapysdr -B ../soapysdr/build
	cmake --build ../soapysdr/build

-include $(wildcard *.d tests/*.d libm2sdr/*.d libliteusb/*.d analyzer/*.d)

.PHONY: clean-gen-streams
clean: clean-gen-streams
clean-gen-streams:
	rm -f tests/gen_streams.txt tests/gen_streams_scalar.txt
