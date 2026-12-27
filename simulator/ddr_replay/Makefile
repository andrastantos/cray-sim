#################################################################################
### Replays a trace of cray-ng's Python DDR controller model against the C++ one (cosim/ddr_model.h)
#################################################################################

ifndef MODE
MODE=release
endif

include ../common.mak

DEP_INC_DIRS = . ../cosim

TARGET_TYPE = EXECUTABLE

SOURCES =
SOURCES += ddr_replay.cpp

SOURCE_LIBS =
SOURCE_LIBS += cosim

LINK_LIBS =

TARGETS =
TARGETS += ddr_replay

include ../engine.mak
