# Deterministic DTMF Detection on QNX Neutrino
#
# QNX build (SDP 8.0, x86_64 QEMU target):
#   source <SDP>/qnxsdp-env.sh   (or run qnxsdp-env.bat on Windows)
#   make qnx
# Host smoke-test build (Linux, logic check only):
#   make host

SRC := src/dtmf_rt.c
HDR := src/dtmf_samples.h
BIN := dtmf_rt

.PHONY: all qnx host samples clean

all: qnx

samples: $(HDR)

$(HDR): tools/gen_samples.py
	python3 tools/gen_samples.py

qnx: $(HDR)
	qcc -Vgcc_ntox86_64 -O2 -Wall -o $(BIN) $(SRC) -lm

host: $(HDR)
	cc -O2 -Wall -o $(BIN) $(SRC) -lm -lpthread

clean:
	rm -f $(BIN)
