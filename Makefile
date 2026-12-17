CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=c11 -fPIC -fvisibility=hidden -Isrc
LDFLAGS ?=
LDLIBS  ?= -lm

# Explicit cross-statement FMA contraction can round scalar and SIMD
# expressions differently. Keep the original kernels for those builds.
DSP_CFLAGS = $(CFLAGS)
ifneq (,$(filter -ffp-contract=fast,$(CFLAGS)))
DSP_CFLAGS += -DNH_NO_SIMD
endif

DSP_SRC = src/dsp.c src/ini.c src/device.c
PLUGIN_SRC = src/nahimic_ladspa.c
HEADERS = src/speaker.h src/dsp.h src/dsp_avx.h src/dsp_avx512.h src/ctl.h src/ini.h src/device.h src/profiles.h src/ladspa.h

all: nahimic_ladspa.so nahimic_capture.so nahimic-tui offline-test ctl-dump dsp-test

nahimic_ladspa.so: $(PLUGIN_SRC) $(DSP_SRC) $(HEADERS)
	$(CC) $(DSP_CFLAGS) $(LDFLAGS) -shared -o $@ $(PLUGIN_SRC) $(DSP_SRC) $(LDLIBS)

nahimic_capture.so: src/capture.c $(DSP_SRC) $(HEADERS)
	$(CC) $(DSP_CFLAGS) $(LDFLAGS) -shared -o $@ src/capture.c $(DSP_SRC) $(LDLIBS)

offline-test: host/offline.c $(DSP_SRC) $(HEADERS)
	$(CC) $(DSP_CFLAGS) -o $@ host/offline.c $(DSP_SRC) -ldl $(LDLIBS)

dsp-test: tests/dsp_test.c src/dsp.c $(HEADERS)
	$(CC) $(DSP_CFLAGS) -fvisibility=default -o $@ tests/dsp_test.c src/dsp.c $(LDLIBS)

ctl-dump: tools/ctl-dump.c src/ctl.h
	$(CC) $(CFLAGS) -fvisibility=default -o $@ tools/ctl-dump.c $(LDLIBS)

nahimic-tui: tui/nahimic-tui.c src/ini.c src/ini.h src/ctl.h
	$(CC) $(CFLAGS) -fvisibility=default -o $@ tui/nahimic-tui.c src/ini.c $(LDLIBS)

# point these at the vendor files you extracted from your own installation:
#   PROFILES / PRESETS / DEVICE  for the tuning data, HRTF_DIR for the HRTF sets.
HRTF_DIR ?= vendor/Assets/HRTF

hrir:
	@test -d "$(HRTF_DIR)" || { \
	  echo "HRTF_DIR is not set: point it at the Assets/HRTF folder of the Nahimic app package"; \
	  exit 1; }
	mkdir -p data/hrir
	for s in 1008 1013 1022 1032 1048; do \
	  python3 tools/hrir_import.py "$(HRTF_DIR)/Binaural_medium_LISTEN$${s}_48000.hex" data/hrir/listen$$s.bin; \
	done

profiles:
	@test -n "$(DEVICE)" -a -n "$(PROFILES)" -a -n "$(PRESETS)" || { \
	  echo "set DEVICE, PROFILES and PRESETS to the extracted .nsx files and EQ presets"; \
	  exit 1; }
	python3 tools/gen_profiles.py \
	  --device "$(DEVICE)" \
	  --profiles "$(PROFILES)" \
	  --presets "$(PRESETS)" \
	  --out src/profiles.h

check-dsp-vectors:
	@set -eu; \
	tmp=$$(mktemp -d); \
	trap 'rm -rf -- "$$tmp"' EXIT; \
	$(CC) $(DSP_CFLAGS) $(LDFLAGS) -DNH_NO_SIMD tests/dsp_vectors.c src/dsp.c -o "$$tmp/scalar" $(LDLIBS); \
	$(CC) $(DSP_CFLAGS) $(LDFLAGS) -DNH_NO_AVX512 tests/dsp_vectors.c src/dsp.c -o "$$tmp/noavx512" $(LDLIBS); \
	$(CC) $(DSP_CFLAGS) $(LDFLAGS) tests/dsp_vectors.c src/dsp.c -o "$$tmp/default" $(LDLIBS); \
	"$$tmp/scalar" > "$$tmp/scalar.pcm"; \
	"$$tmp/noavx512" > "$$tmp/noavx512.pcm"; \
	"$$tmp/default" > "$$tmp/default.pcm"; \
	cmp "$$tmp/scalar.pcm" "$$tmp/noavx512.pcm"; \
	cmp "$$tmp/scalar.pcm" "$$tmp/default.pcm"; \
	echo "PASS: FFT and convolution match the scalar backend bit for bit"; \
	$(CC) $(DSP_CFLAGS) -frounding-math $(LDFLAGS) -DNH_ONLY_ROUNDING -DNH_NO_SIMD tests/dsp_vectors.c src/dsp.c -o "$$tmp/scalar_round" $(LDLIBS); \
	$(CC) $(DSP_CFLAGS) -frounding-math $(LDFLAGS) -DNH_ONLY_ROUNDING -DNH_NO_AVX512 tests/dsp_vectors.c src/dsp.c -o "$$tmp/noavx512_round" $(LDLIBS); \
	$(CC) $(DSP_CFLAGS) -frounding-math $(LDFLAGS) -DNH_ONLY_ROUNDING tests/dsp_vectors.c src/dsp.c -o "$$tmp/default_round" $(LDLIBS); \
	"$$tmp/scalar_round" > "$$tmp/scalar_round.pcm"; \
	"$$tmp/noavx512_round" > "$$tmp/noavx512_round.pcm"; \
	"$$tmp/default_round" > "$$tmp/default_round.pcm"; \
	cmp "$$tmp/scalar_round.pcm" "$$tmp/noavx512_round.pcm"; \
	cmp "$$tmp/scalar_round.pcm" "$$tmp/default_round.pcm"; \
	echo "PASS: non-default rounding matches the scalar backend bit for bit"

check-speaker:
	@set -eu; \
	tmp=$$(mktemp -d); \
	trap 'rm -rf -- "$$tmp"' EXIT; \
	$(CC) $(DSP_CFLAGS) $(LDFLAGS) -UNDEBUG tests/speaker_test.c src/dsp.c -o "$$tmp/test" $(LDLIBS); \
	"$$tmp/test" "$$tmp/synthetic.nhm"

check: all check-dsp-vectors check-speaker
	./tests/run.sh

install: all
	./install.sh

clean:
	rm -f nahimic_ladspa.so nahimic_capture.so nahimic-tui offline-test ctl-dump dsp-test

.PHONY: all check-speaker clean profiles hrir check check-dsp-vectors install
