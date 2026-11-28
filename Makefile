EXTENSION = pg_prism
MODULE_big = pg_prism
OBJS = src/pg_prism.o src/prism_worker.o src/prism_route.o src/prism_cost.o src/prism_explain.o src/prism_storage.o src/prism_numeric.o
DATA = sql/pg_prism--0.1.0.sql sql/pg_prism--0.1.0--0.1.1.sql \
       sql/pg_prism--0.1.1--0.1.2.sql sql/pg_prism--0.1.2--0.1.3.sql \
       sql/pg_prism--0.1.3--0.1.4.sql sql/pg_prism--0.1.4--0.1.5.sql \
       sql/pg_prism--0.1.5--0.1.6.sql sql/pg_prism--0.1.6--0.1.7.sql \
       sql/pg_prism--0.1.7--0.1.8.sql

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
ifeq ($(wildcard $(PGXS)),)
$(error PostgreSQL development files not found. Set PG_CONFIG to a PostgreSQL 18 or 19 installation)
endif

PG_PKGLIBDIR := $(shell $(PG_CONFIG) --pkglibdir)
PRISM_RELEASE := $(shell cat VERSION)
DUCKDB_INCLUDEDIR ?= $(shell $(PG_CONFIG) --includedir)
DUCKDB_LIBDIR ?= $(PG_PKGLIBDIR)

PG_CPPFLAGS += -I$(DUCKDB_INCLUDEDIR) -DPRISM_RELEASE='"$(PRISM_RELEASE)"'

HOST_OS := $(shell uname -s)
DUCKDB_RPATH := $(DUCKDB_LIBDIR)
# Keep side-by-side installs independent of the PostgreSQL build prefix.
ifeq ($(abspath $(DUCKDB_LIBDIR)),$(abspath $(PG_PKGLIBDIR)))
ifeq ($(HOST_OS),Darwin)
DUCKDB_RPATH := @loader_path
else ifeq ($(HOST_OS),Linux)
DUCKDB_RPATH := '$$ORIGIN'
endif
endif
SHLIB_LINK += -L$(DUCKDB_LIBDIR) -lduckdb -Wl,-rpath,$(DUCKDB_RPATH)

include $(PGXS)

$(OBJS): src/pg_prism.h
src/pg_prism.o: VERSION
src/prism_route.o src/prism_explain.o: src/prism_explain.h
src/prism_route.o src/prism_cost.o: src/prism_cost.h
src/prism_numeric.o src/prism_worker.o: src/prism_numeric.h

# Match the DuckDB version used by the pg_duckdb adapter. An explicit source
# directory lets package builders supply the signed files without downloads.
DUCKDB_VERSION := v2.0.1
DUCKDB_ARCH := $(shell uname -m | sed -e 's/^x86_64$$/amd64/' -e 's/^aarch64$$/arm64/')
DUCKDB_OS := $(shell echo $(HOST_OS) | sed -e 's/^Darwin$$/osx/' -e 's/^Linux$$/linux/')
DUCKDB_PLATFORM ?= $(DUCKDB_OS)_$(DUCKDB_ARCH)
ifeq ($(origin DUCKDB_BUNDLE_DIR),undefined)
DUCKDB_BUNDLE_DIR := $(CURDIR)/.duckdb-bundle/$(DUCKDB_VERSION)/$(DUCKDB_PLATFORM)
$(DUCKDB_BUNDLE_DIR)/%.duckdb_extension:
	$(MKDIR_P) "$(dir $@)"
	@set -eu; \
	  temp=$$(mktemp -d "$(dir $@).download-XXXXXX"); \
	  trap 'rm -f "$$temp/extension.gz" "$$temp/extension"; rmdir "$$temp"' EXIT; \
	  curl --fail --location --retry 3 --silent --show-error \
	       --output "$$temp/extension.gz" \
	       "https://extensions.duckdb.org/$(DUCKDB_VERSION)/$(DUCKDB_PLATFORM)/$*.duckdb_extension.gz"; \
	  gzip -dc "$$temp/extension.gz" > "$$temp/extension"; \
	  mv "$$temp/extension" "$@"
endif

DUCKDB_EXTENSIONS := httpfs.duckdb_extension quack.duckdb_extension
DUCKDB_BUNDLE_FILES := $(addprefix $(DUCKDB_BUNDLE_DIR)/,$(DUCKDB_EXTENSIONS))
DUCKDB_INSTALL_DIR = $(DESTDIR)$(datadir)/extension/pg_prism

.PHONY: prism-module duckdb-bundle install-duckdb-bundle uninstall-duckdb-bundle
prism-module: $(shlib)
duckdb-bundle: $(DUCKDB_BUNDLE_FILES)
all: duckdb-bundle
install: install-duckdb-bundle
install-duckdb-bundle: duckdb-bundle
	$(MKDIR_P) "$(DUCKDB_INSTALL_DIR)"
	$(INSTALL_DATA) $(foreach file,$(DUCKDB_BUNDLE_FILES),"$(file)") "$(DUCKDB_INSTALL_DIR)/"

uninstall: uninstall-duckdb-bundle
uninstall-duckdb-bundle:
	rm -f $(foreach file,$(DUCKDB_EXTENSIONS),"$(DUCKDB_INSTALL_DIR)/$(file)")
