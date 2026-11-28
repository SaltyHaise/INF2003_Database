# pgm_date: PGM (Piecewise Geometric Model) index access method for date.
#
#   make PG_CONFIG=/usr/pgsql-18/bin/pg_config with_llvm=no
#
# with_llvm=no: the PGDG build enables JIT bitcode, but clang is not
# installed and JIT inlining of this module is not needed.

MODULE_big = pgm_date
OBJS = \
	src/pgm_handler.o \
	src/pgm_page.o \
	src/pgm_build.o \
	src/pgm_insert.o \
	src/pgm_scan.o \
	src/pgm_vacuum.o \
	src/pgm_model.o

EXTENSION = pgm_date
DATA = pgm_date--1.0.sql
REGRESS = pgm_install pgm_query pgm_int4 pgm_unique pgm_modify pgm_features
ISOLATION = pgm_concurrency pgm_unique_conc
TAP_TESTS = 1

PGM_INC = $(srcdir)/../third_party/PGM-index/include
PG_CPPFLAGS = -I$(srcdir)/src -isystem $(PGM_INC)
PG_CXXFLAGS = -std=c++17
SHLIB_LINK = -lstdc++

PG_CONFIG ?= /usr/pgsql-18/bin/pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
