/* src/test/modules/test_plan_variants/test_plan_variants--1.0.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION test_plan_variants" to load this file. \quit

CREATE FUNCTION plan_variants(query text,
                              max_candidates int DEFAULT 1000,
                              seed bigint DEFAULT 0,
                              OUT variant int,
                              OUT advice text,
                              OUT total_cost float8,
                              OUT roundtrip_ok bool)
RETURNS SETOF record
AS 'MODULE_PATHNAME'
LANGUAGE C STRICT VOLATILE;
