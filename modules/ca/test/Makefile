#*************************************************************************
# Copyright (c) 2026 ITER Organization.
# SPDX-License-Identifier: EPICS
# EPICS BASE is distributed subject to a Software License Agreement found
# in file LICENSE that is included with this distribution.
#*************************************************************************

TOP = ../../..
include $(TOP)/configure/CONFIG

# allow tests to peek at private headers
USR_CPPFLAGS += -I$(TOP)/modules/ca/src/client

PROD_LIBS += Com

TESTPROD_HOST += searchRingTest
searchRingTest_SRCS += searchRingTest.cpp
TESTS += searchRingTest

# without a file system image RTEMS tries to mount a remote one at boot
PROD_SRCS_RTEMS += rtemsTestData.c

TESTSCRIPTS_HOST += $(TESTS:%=%.t)
ifneq ($(filter $(T_A),$(CROSS_COMPILER_RUNTEST_ARCHS)),)
TESTPROD += $(TESTPROD_HOST)
TESTSCRIPTS += $(TESTS:%=%.t)
endif

include $(TOP)/configure/RULES
