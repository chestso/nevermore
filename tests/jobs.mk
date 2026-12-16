# jobs.mk - `make check` runs the suite's tests CONCURRENTLY (see the
# note in tests/Makefile.am, which -includes this file).
#
# GNU make only, on purpose: this is make's own conditional vocabulary,
# and automake's -Werror portability walk cannot read it in a
# Makefile.am. The harness is one `.log` rule per test, so -j is what
# overlaps the tests.
#
# The flag is added only when the caller brought no parallelism of its
# own: a `-j` on the command line, or an inherited --jobserver-auth (a
# sub-make of a parallel build), is used as is. MAKEFLAGS is emptied
# first because automake's rule for the variable demands `=` before
# `+=`; make itself re-adds the options it was started with.
#
# NM_TEST_JOBS is the width: the online CPU count, and NM_TEST_JOBS=1
# the serial run (a `-j1` on the command line works too).

NM_TEST_JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
ifeq (,$(filter -j% --jobserver-auth%,$(MAKEFLAGS)))
MAKEFLAGS =
MAKEFLAGS += -j$(NM_TEST_JOBS)
endif
