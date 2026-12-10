# SRAM design-space search (PLAN_sram_dse.md). The cost model is the compiler's own header.
TILING := ../mlir/tiling
CXXFLAGS ?= -O3 -std=c++17 -Wall -Wextra

sram_dse: sram_dse.cpp $(TILING)/HasCostModel.h
	$(CXX) $(CXXFLAGS) -I$(TILING) -o $@ sram_dse.cpp

clean:
	rm -f sram_dse
.PHONY: clean

