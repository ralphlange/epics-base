#*************************************************************************
# Copyright (c) 2026 ITER Organization.
# SPDX-License-Identifier: EPICS
# EPICS BASE is distributed subject to a Software License Agreement found
# in file LICENSE that is included with this distribution.
#*************************************************************************

# CA search benchmark (not run by 'make runtests')
#
#   perl searchBench.pl --help
#
# Needs 127.0.0.0/8 on the loopback interface, so Linux only.

TOP = ../../../..
include $(TOP)/configure/CONFIG

ifeq ($(OS_CLASS),Linux)
TESTPROD_HOST += searchBenchIoc
searchBenchIoc_SRCS += searchBenchIoc.cpp
searchBenchIoc_LIBS += ca Com
searchBenchIoc_SYS_LIBS += pthread

TESTPROD_HOST += searchBenchClient
searchBenchClient_SRCS += searchBenchClient.c
searchBenchClient_LIBS += ca Com
endif

include $(TOP)/configure/RULES
