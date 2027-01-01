# Dual-compiler Makefile for Polymarket v2 scanner + Wallet Finder v10 (FTLC 0.6.1 + GCC 15.2)
FTLC      ?= $(HOME)/.ftlc/bin/ftlc-quant
CXX       ?= g++
BUILD_DIR := build

COMMON_INC := -Iinclude
SIMD_INC   := -Ithird_party
FTLC_FLAGS := -std=c++23 -j 1 -O3 -march=native -Wall -Wextra -Werror $(COMMON_INC)
GCC_FLAGS  := -std=c++23 -O3 -march=native -fno-fast-math -ffp-contract=off -Wall -Wextra -Werror $(COMMON_INC)
INGEST_LD  := -lcurl -lssl -lcrypto -pthread
WF_LD      := -lcurl -lsqlite3 -lz -pthread

.PHONY: all vendor ftlc gcc scanner wallet_eval wallet_finder test verify clean

all: ftlc gcc scanner wallet_eval wallet_finder

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

vendor:
	mkdir -p third_party
	curl -fsSL "https://raw.githubusercontent.com/simdjson/simdjson/master/singleheader/simdjson.h" -o third_party/simdjson.h
	curl -fsSL "https://raw.githubusercontent.com/simdjson/simdjson/master/singleheader/simdjson.cpp" -o third_party/simdjson.cpp

ftlc: $(BUILD_DIR)
	$(FTLC) $(FTLC_FLAGS) --facts=$(BUILD_DIR)/scanner_core.facts.json \
		-o $(BUILD_DIR)/scanner_core_ftlc src/scanner_core.cpp

gcc: $(BUILD_DIR)
	$(CXX) $(GCC_FLAGS) \
		-o $(BUILD_DIR)/scanner_core_gcc src/scanner_core.cpp

$(BUILD_DIR)/simdjson.o: third_party/simdjson.cpp third_party/simdjson.h | $(BUILD_DIR)
	$(CXX) -std=c++23 -O3 -march=native -c third_party/simdjson.cpp -o $@

scanner: $(BUILD_DIR) $(BUILD_DIR)/simdjson.o
	$(CXX) $(GCC_FLAGS) $(SIMD_INC) \
		src/pm_scanner.cpp src/ingest/gamma_clob.cpp src/ingest/ws_client.cpp \
		$(BUILD_DIR)/simdjson.o $(INGEST_LD) \
		-o $(BUILD_DIR)/pm_scanner

wallet_eval: $(BUILD_DIR)
	$(FTLC) $(FTLC_FLAGS) --facts=$(BUILD_DIR)/wallet_eval.facts.json \
		-o $(BUILD_DIR)/wallet_eval_ftlc src/wallet_eval_core.cpp
	$(CXX) $(GCC_FLAGS) \
		-o $(BUILD_DIR)/wallet_eval_gcc src/wallet_eval_core.cpp

wallet_finder: $(BUILD_DIR) $(BUILD_DIR)/simdjson.o
	$(CXX) $(GCC_FLAGS) $(SIMD_INC) \
		src/wallet_finder.cpp $(BUILD_DIR)/simdjson.o $(WF_LD) \
		-o $(BUILD_DIR)/pm_wallet_finder

test: $(BUILD_DIR)
	$(CXX) $(GCC_FLAGS) -o $(BUILD_DIR)/test_scanner tests/test_scanner.cpp
	./$(BUILD_DIR)/test_scanner

verify: ftlc gcc wallet_eval test
	@./$(BUILD_DIR)/scanner_core_ftlc --self-test --no-timing > $(BUILD_DIR)/out_ftlc.txt
	@./$(BUILD_DIR)/scanner_core_gcc  --self-test --no-timing > $(BUILD_DIR)/out_gcc.txt
	@diff -u $(BUILD_DIR)/out_ftlc.txt $(BUILD_DIR)/out_gcc.txt
	@$(FTLC) $(COMMON_INC) --diff-opt src/scanner_core.cpp --self-test --no-timing
	@./$(BUILD_DIR)/wallet_eval_ftlc > $(BUILD_DIR)/we_ftlc.txt
	@./$(BUILD_DIR)/wallet_eval_gcc  > $(BUILD_DIR)/we_gcc.txt
	@diff -u $(BUILD_DIR)/we_ftlc.txt $(BUILD_DIR)/we_gcc.txt
	@$(FTLC) $(COMMON_INC) --diff-opt src/wallet_eval_core.cpp
	@echo "PARITY + DIFF-OPT + UNIT TESTS OK (scanner_core + wallet_eval: ftlc-quant == g++ 15.2)"

clean:
	rm -rf $(BUILD_DIR)

# ==================== v11 FTLC 0.6.1 8-PLUGIN TURBO STACK ====================
FTLC_PM := build/ftlc-pm
FTLC_SRC := $(HOME)/.ftlc/src/ftlc

$(FTLC_PM): plugins/pmgate_plugin.cpp plugins/ftlc_plugins.inc
	@mkdir -p build
	@DIGEST=$$(sha256sum "$(FTLC_SRC)/build/gen/rtmemo.inc" | cut -c1-64); \
	~/.ftlc/bin/ftlc -std=c++23 -O3 -DFTLC_RTMEMO_IMAGE="$$DIGEST" -DFTLC_PLUGINS \
		-I$(CURDIR)/plugins -I"$(FTLC_SRC)/src" -I"$(FTLC_SRC)/plugins" -I"$(FTLC_SRC)/build/gen" \
		"$(FTLC_SRC)/src/unity.cpp" -static -o $(FTLC_PM)

wallet_ftlc: $(FTLC_PM) src/pm_wallet_ftlc.cpp config/gates.pmgate config/engine.toml config/cache_schema.sql
	@mkdir -p build data
	$(FTLC_PM) -std=c++23 -O3 -fdlopen -Wall -Wextra -Werror \
		--facts=build/pm_wallet_ftlc_facts.json \
		src/pm_wallet_ftlc.cpp -o build/pm_wallet_ftlc

verify_ftlc_v11: $(FTLC_PM) wallet_ftlc src/wallet_ftlc_kernel.cpp src/wallet_ftlc_verify.cpp
	$(FTLC_PM) -std=c++23 -O3 -Wall -Wextra -Werror -Iinclude --facts=build/wallet_ftlc_facts.json \
		src/wallet_ftlc_kernel.cpp src/wallet_ftlc_verify.cpp -o build/wallet_ftlc_verify
	./build/wallet_ftlc_verify
	$(FTLC_PM) -std=c++23 -Iinclude --diff-opt src/wallet_ftlc_kernel.cpp src/wallet_ftlc_verify.cpp
	@echo "FTLC v11 8-PLUGIN VERIFICATION OK!"
