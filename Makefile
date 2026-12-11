CXX ?= g++
CXXFLAGS ?= -std=c++17 -O3 -g -Wall -Wextra -Iinclude
LDFLAGS ?= -pthread

SRC := src/automaton.cpp src/scanner.cpp
OBJ := $(SRC:.cpp=.o)

.PHONY: all test bench clean

all: test_correctness bench

test: test_correctness
	./test_correctness

test_correctness: $(OBJ) tests/test_correctness.cpp
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

bench: $(OBJ) bench/bench.cpp
	$(CXX) $(CXXFLAGS) $^ -o bench_runner $(LDFLAGS)

clean:
	rm -f $(OBJ) test_correctness bench_runner
