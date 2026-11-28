# Standalone unit tests for the PGM C ABI (no PostgreSQL needed).
#   make -C pgm_date/test check
# _GLIBCXX_ASSERTIONS adds bounds checks to std::vector inside the library.

CXX ?= g++
CC ?= gcc
PGM_INC = ../../third_party/PGM-index/include
CXXFLAGS = -std=c++17 -O2 -g -Wall -Wextra -Werror -D_GLIBCXX_ASSERTIONS \
           -I../src -isystem $(PGM_INC)

test_pgm_model: test_pgm_model.cpp ../src/pgm_model.cpp ../src/pgm_model.h
	$(CXX) $(CXXFLAGS) -o $@ test_pgm_model.cpp ../src/pgm_model.cpp

check: test_pgm_model
	$(CC) -std=c99 -pedantic -Wall -Werror -fsyntax-only -x c ../src/pgm_model.h
	./test_pgm_model

clean:
	rm -f test_pgm_model

.PHONY: check clean
