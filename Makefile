PYTHON ?= python3
.DEFAULT_GOAL := help

.PHONY: help check-public host sim sim-smoke
help:
	@echo "check-public  Verify protected RTL package and hygiene rules"
	@echo "host          Build the U200 XRT runner"
	@echo "sim           Run the full encrypted attention_selftest in XSim (bit-exact)"
	@echo "sim-smoke     Run the fast encrypted AXI-Lite CSR smoke test in XSim"

check-public:
	$(PYTHON) scripts/check_public.py

host:
	$(MAKE) -C sw

sim: check-public
	$(PYTHON) sim/run_xsim.py --mode attention

sim-smoke: check-public
	$(PYTHON) sim/run_xsim.py --mode smoke
