# Makefile for command external

lib.name = command

class.sources = command.c

datafiles = command-help.pd \
            command-meta.pd \
            LICENSE.txt \
            README.md

# command external is Unix-only. Don't build anything on Windows
define forWindows
  classes :=
  executables :=
  all: ;
  install-executables: ;
  install-lib: ;
  install-datadirs: ;
  install-datafiles: ;
endef

# This Makefile is based on the Makefile from pd-lib-builder written by
# Katja Vetter. You can get it from:
# https://github.com/pure-data/pd-lib-builder

PDLIBBUILDER_DIR=pd-lib-builder/
include $(firstword $(wildcard $(PDLIBBUILDER_DIR)/Makefile.pdlibbuilder Makefile.pdlibbuilder))
