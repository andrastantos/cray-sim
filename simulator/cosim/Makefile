#################################################################################
### Co-simulation library: checks an RTL CPU against cray-sim (see cosim.h)
#################################################################################

ifndef MODE
MODE=release
endif

include ../common.mak

TARGET_TYPE = LIBRARY

SOURCES =
SOURCES += cosim.cpp
SOURCES += ddr_model.cpp
SOURCES += ddr_contract.cpp

SOURCE_LIBS =

LINK_LIBS =

TARGETS =
TARGETS += cosim

include ../engine.mak
