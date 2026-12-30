export NO_DEP_LIBS = true

include common.mak

SOURCES = 
SOURCES += sim_lib
SOURCES += httpd
ifeq ($(SYSTEM),mingw)
SOURCES += pdcurses
endif
SOURCES += cray_disasm
SOURCES += cray_sim
SOURCES += ds_edit
SOURCES += ddisk_extractor
SOURCES += dump
SOURCES += bin_patch
SOURCES += exp_disk_create
SOURCES += file_splitter
SOURCES += iop_disasm
SOURCES += ovl_split
SOURCES += pl_extractor
SOURCES += tap_edit
SOURCES += tap_extractor
SOURCES += mkfs_unicos
SOURCES += bcpio_extractor
SOURCES += fp_test
SOURCES += fp_vectors
SOURCES += cosim
SOURCES += cosim_selftest
SOURCES += ddr_replay

# The library directories (from SOURCE_LIBS in its Makefile) a directory links against. Its make
# waits for theirs, so with -j a tool doesn't link the old (or a half-written) library while the
# library is being rebuilt. Filtered by SOURCES as some are platform-specific (pdcurses).
LOCAL_LIBS = $(filter $(SOURCES),$(shell sed -n 's/^SOURCE_LIBS *+= *//p' $(1)/Makefile))

define TEMPLATE
.PHONY: $(1)
all: $(1)
build: $(1)
clean: $(1)
depclean: $(1)
$(1): $(call LOCAL_LIBS,$(1))
	$(MAKE) $(MAKECMDGOALS) -C $(1)
endef

$(foreach src,$(SOURCES),$(eval $(call TEMPLATE,$(src))))
