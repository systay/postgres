# src/test/modules/test_plan_variants/Makefile

PGFILEDESC = "test_plan_variants - test PostgreSQL by planning queries every way pg_plan_advice allows"

MODULE_big = test_plan_variants
OBJS = \
	$(WIN32RES) \
	test_plan_variants.o \
	tpv_check.o \
	tpv_enumerate.o

EXTENSION = test_plan_variants
DATA = test_plan_variants--1.0.sql

REGRESS = test_plan_variants

EXTRA_INSTALL = contrib/pg_plan_advice

TAP_TESTS = 1

ifdef USE_PGXS
PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
override CPPFLAGS += -I$(includedir_server)/contrib/pg_plan_advice
else
subdir = src/test/modules/test_plan_variants
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
override CPPFLAGS += -I$(top_srcdir)/contrib/pg_plan_advice
endif

REGRESS_SHLIB=$(abs_top_builddir)/src/test/regress/regress$(DLSUFFIX)
export REGRESS_SHLIB
