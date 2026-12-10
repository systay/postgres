# Copyright (c) 2026, PostgreSQL Global Development Group

test_plan_variants_sources = files(
  'test_plan_variants.c',
  'tpv_check.c',
  'tpv_enumerate.c',
)

if host_system == 'windows'
  test_plan_variants_sources += rc_lib_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'test_plan_variants',
    '--FILEDESC', 'test_plan_variants - test PostgreSQL by planning queries every way pg_plan_advice allows',])
endif

test_plan_variants = shared_module('test_plan_variants',
  test_plan_variants_sources,
  include_directories: pg_plan_advice_inc,
  kwargs: pg_test_mod_args,
)
test_install_libs += test_plan_variants

test_install_data += files(
  'test_plan_variants.control',
  'test_plan_variants--1.0.sql',
)

tests += {
  'name': 'test_plan_variants',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'regress': {
    'sql': [
      'test_plan_variants',
    ],
  },
  'tap': {
    'tests': [
      't/001_variants_regress.pl',
      't/002_tpch.pl',
    ],
    # It runs the core regression suite with every query planned many
    # times over.
    'test_kwargs': {'priority': 50, 'timeout': 3000}
  },
}
