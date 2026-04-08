# matchbox -- zero-dependency build. Only zlib (ships with macOS) is linked,
# and only by the ITCH replay tool.

CXX      := clang++
CXXFLAGS := -std=c++20 -Wall -Wextra -Wpedantic -Iinclude -Itests
RELEASE  := -O3 -DNDEBUG
DEBUG    := -O0 -g -fsanitize=address,undefined

BUILD := build

.PHONY: all test fuzz fuzz-long bench replay mm clean

all: test

$(BUILD):
	mkdir -p $(BUILD)

# ---- correctness -----------------------------------------------------------

$(BUILD)/test_book: tests/test_book.cpp include/matchbox/*.hpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(DEBUG) tests/test_book.cpp -o $@

test: $(BUILD)/test_book
	./$(BUILD)/test_book

$(BUILD)/fuzz: src/fuzz.cpp include/matchbox/*.hpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(DEBUG) src/fuzz.cpp -o $@

$(BUILD)/fuzz_fast: src/fuzz.cpp include/matchbox/*.hpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(RELEASE) src/fuzz.cpp -o $@

fuzz: $(BUILD)/fuzz
	./$(BUILD)/fuzz 1000000 4          # 1M ops x 4 seeds, ASan+UBSan

fuzz-long: $(BUILD)/fuzz_fast
	./$(BUILD)/fuzz_fast 10000000 16   # 10M ops x 16 seeds, release speed

# ---- performance ------------------------------------------------------------

$(BUILD)/bench: src/bench.cpp include/matchbox/*.hpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(RELEASE) src/bench.cpp -o $@

bench: $(BUILD)/bench
	./$(BUILD)/bench | tee results/bench.csv

# ---- real data --------------------------------------------------------------

$(BUILD)/replay: src/replay.cpp include/matchbox/*.hpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(RELEASE) src/replay.cpp -lz -o $@

replay: $(BUILD)/replay
	./$(BUILD)/replay data/01302020.NASDAQ_ITCH50.gz $(SYMS)

# ---- market-maker simulation -------------------------------------------------

$(BUILD)/mm_sim: src/mm_sim.cpp include/matchbox/*.hpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(RELEASE) src/mm_sim.cpp -o $@

mm: $(BUILD)/mm_sim
	./$(BUILD)/mm_sim        # writes results/mm_sim.csv itself

clean:
	rm -rf $(BUILD)
