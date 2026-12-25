#################################################################################
### Self-test of the co-simulation checker against a software core (no RTL)
#################################################################################

ifndef MODE
MODE=release
endif

include ../common.mak

DEP_INC_DIRS = . ../sim_lib ../httpd ../cosim

TARGET_TYPE = EXECUTABLE

SOURCES =
SOURCES += cosim_selftest.cpp

SOURCE_LIBS =
SOURCE_LIBS += cosim
SOURCE_LIBS += sim_lib

LINK_LIBS =
LINK_LIBS += $(COMMON_LIBS)

TARGETS =
TARGETS += cosim_selftest

include ../engine.mak
