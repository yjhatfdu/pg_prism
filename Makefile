EXTENSION = pg_prism
.DEFAULT_GOAL := all
MODULE_big = pg_prism
OBJS = src/pg_prism.o src/prism_worker.o src/prism_route.o src/prism_hybrid.o src/prism_cost.o src/prism_explain.o src/prism_storage.o src/prism_numeric.o src/prism_percentile.o
DATA = sql/pg_prism--0.1.0.sql sql/pg_prism--0.1.0--0.1.1.sql \
       sql/pg_prism--0.1.1--0.1.2.sql sql/pg_prism--0.1.2--0.1.3.sql \
       sql/pg_prism--0.1.3--0.1.4.sql sql/pg_prism--0.1.4--0.1.5.sql \
       sql/pg_prism--0.1.5--0.1.6.sql sql/pg_prism--0.1.6--0.1.7.sql \
       sql/pg_prism--0.1.7--0.1.8.sql

DEPS_PLATFORM ?= $(shell bash tools/dependencies.sh platform)
DEPS_DIR ?= $(CURDIR)/.prism-deps/$(DEPS_PLATFORM)
DEPS_ARCHIVE ?= $(CURDIR)/.prism-deps/pg_prism-deps-$(DEPS_PLATFORM).tar.gz

.PHONY: download-deps archive-deps
download-deps:
	bash tools/dependencies.sh fetch "$(DEPS_PLATFORM)" "$(abspath $(DEPS_DIR))"

archive-deps: download-deps
	mkdir -p "$(dir $(DEPS_ARCHIVE))"
	bash tools/dependencies.sh archive "$(DEPS_PLATFORM)" "$(abspath $(DEPS_DIR))" "$(abspath $(DEPS_ARCHIVE))"

# Downloading inputs does not require PostgreSQL or build tools.
ifneq ($(filter-out download-deps archive-deps,$(or $(MAKECMDGOALS),all)),)

ifneq ($(origin PGXS),undefined)
ifeq ($(origin PG_CONFIG),undefined)
PG_CONFIG := $(shell for candidate in "$(dir $(PGXS))../../../../bin/pg_config" \
    "$(dir $(PGXS))../../../../../bin/pg_config" pg_config; do \
    candidate_pgxs=$$("$$candidate" --pgxs 2>/dev/null) && \
    [ "$$candidate_pgxs" -ef "$(PGXS)" ] && { echo "$$candidate"; break; }; done)
endif
endif
PG_CONFIG ?= pg_config
config_pgxs := $(shell "$(PG_CONFIG)" --pgxs 2>/dev/null)
PGXS ?= $(config_pgxs)
ifeq ($(wildcard $(PGXS)),)
$(error PostgreSQL development files not found. Set PG_CONFIG to a PostgreSQL 18 or 19 installation)
endif
ifneq ($(realpath $(PGXS)),$(realpath $(config_pgxs)))
$(error PGXS must match PG_CONFIG. Set PG_CONFIG to the pg_config for $(PGXS))
endif

PG_PKGLIBDIR := $(shell "$(PG_CONFIG)" --pkglibdir)
pg_sdk_version := $(shell "$(PG_CONFIG)" --version)
PRISM_RELEASE := $(shell cat VERSION)
HOST_OS := $(shell uname -s)

# External dependency paths retain the standalone PGXS build.
ifeq ($(origin MANAGED_DEPS),undefined)
MANAGED_DEPS := $(if $(filter undefined-undefined-undefined,$(origin DUCKDB_LIBDIR)-$(origin DUCKDB_INCLUDEDIR)-$(origin DUCKDB_BUNDLE_DIR)),1,0)
endif
ifeq ($(MANAGED_DEPS),1)
ifneq ($(DEPS_PLATFORM),$(shell bash tools/dependencies.sh platform))
$(error DEPS_PLATFORM must match the build host. Set it to the target platform when downloading only)
endif
pg_build_key := $(shell printf '%s\n' "$(realpath $(PGXS))" "$(pg_sdk_version)" | cksum | cut -d' ' -f1)
adapter_pg_config := $(abspath $(shell command -v "$(PG_CONFIG)"))
DEPS_BUILD_DIR ?= $(CURDIR)/.prism-build/$(DEPS_PLATFORM)-$(pg_build_key)
prism_deps_build := $(abspath $(DEPS_BUILD_DIR))
prism_prepared := $(prism_deps_build)/.prepared
DUCKDB_LIBDIR := $(prism_deps_build)/duckdb
DUCKDB_INCLUDEDIR := $(DUCKDB_LIBDIR)
DUCKDB_BUNDLE_DIR := $(prism_deps_build)/extensions
override enable_rpath = no
ifeq ($(HOST_OS),Darwin)
DUCKDB_RPATH := @loader_path/pg_prism
duckdb_shared := libduckdb.dylib
lz4_static := $(shell pkg-config --variable=libdir liblz4)/liblz4.a
adapter_libs = -lc++ $(lz4_static)
else
DUCKDB_RPATH := '$$ORIGIN/pg_prism'
duckdb_shared := libduckdb.so
adapter_libs = -lstdc++ $(shell pkg-config --libs liblz4)
endif
else
DUCKDB_INCLUDEDIR ?= $(shell "$(PG_CONFIG)" --includedir)
DUCKDB_LIBDIR ?= $(PG_PKGLIBDIR)
DUCKDB_RPATH := $(DUCKDB_LIBDIR)
# Keep side-by-side installs independent of the PostgreSQL build prefix.
ifeq ($(abspath $(DUCKDB_LIBDIR)),$(abspath $(PG_PKGLIBDIR)))
ifeq ($(HOST_OS),Darwin)
DUCKDB_RPATH := @loader_path
else ifeq ($(HOST_OS),Linux)
DUCKDB_RPATH := '$$ORIGIN'
endif
endif
endif

PG_CPPFLAGS += -I$(DUCKDB_INCLUDEDIR) -DPRISM_RELEASE='"$(PRISM_RELEASE)"'
PG_CXXFLAGS += -std=c++17
prism_cxx_lib := $(if $(filter Darwin,$(HOST_OS)),-lc++,-lstdc++)
SHLIB_LINK += -L$(DUCKDB_LIBDIR) -lduckdb $(prism_cxx_lib) $(ICU_LIBS) -Wl,-rpath,$(DUCKDB_RPATH)

include $(PGXS)
override BITCODE_CXXFLAGS += -std=c++17

prism_build_config := $(CURDIR)/.prism-build/active-sdk
prism_sdk := $(PGXS)|$(pg_sdk_version)|$(MANAGED_DEPS)|$(DUCKDB_INCLUDEDIR)|$(DUCKDB_LIBDIR)
.PHONY: prism-sdk-check
$(prism_build_config): prism-sdk-check | $(prism_prepared)
	@mkdir -p "$(dir $@)"
	@printf '%s\n' "$(prism_sdk)" | cmp -s "$@" - || printf '%s\n' "$(prism_sdk)" > "$@"

$(OBJS) $(OBJS:.o=.bc): src/pg_prism.h $(prism_build_config)
src/pg_prism.o: VERSION
src/prism_route.o src/prism_explain.o: src/prism_explain.h
src/prism_route.o src/prism_cost.o: src/prism_cost.h
src/prism_numeric.o src/prism_worker.o: src/prism_numeric.h
src/prism_percentile.o src/prism_worker.o src/prism_percentile.bc src/prism_worker.bc: src/prism_percentile.h
# On case-insensitive filesystems, -I. makes the release VERSION file
# shadow the C++ standard library's <version> header.
src/prism_percentile.o src/prism_percentile.bc: override CPPFLAGS := $(filter-out -I. -I./ -I$(srcdir),$(CPPFLAGS))

# Match the DuckDB version used by the pg_duckdb adapter. An explicit source
# directory lets package builders supply the signed files without downloads.
DUCKDB_VERSION := $(shell bash tools/dependencies.sh version)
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

ifeq ($(MANAGED_DEPS),1)
$(prism_prepared): tools/dependencies.sh patches/pg_duckdb-prism-executor.patch $(wildcard $(DEPS_DIR)/*)
	bash tools/dependencies.sh prepare "$(DEPS_PLATFORM)" "$(abspath $(DEPS_DIR))" "$(prism_deps_build)" "$(CURDIR)/patches/pg_duckdb-prism-executor.patch"
ifneq ($(filter download-deps archive-deps,$(MAKECMDGOALS)),)
$(prism_prepared): | download-deps
endif

.PHONY: pg-duckdb install-pg-duckdb uninstall-pg-duckdb
$(OBJS) $(OBJS:.o=.bc): $(prism_prepared) $(prism_build_config)
$(DUCKDB_BUNDLE_FILES): $(prism_prepared)

# The pinned upstream Makefile uses Git's submodule HEAD as a prerequisite.
# Preparation has already supplied the exact source and prebuilt library.
adapter_make = $(MAKE) -C "$(prism_deps_build)/pg_duckdb" \
	-o .git/modules/third_party/duckdb/HEAD -o "$(DUCKDB_LIBDIR)/$(duckdb_shared)" \
	PG_CONFIG="$(adapter_pg_config)" PG_DUCKDB_VERSION="$(shell bash tools/dependencies.sh adapter-version)" \
	enable_rpath=no FULL_DUCKDB_LIB="$(DUCKDB_LIBDIR)/$(duckdb_shared)" \
	PG_DUCKDB_LINK_FLAGS="-Wl,-rpath,$(subst $$,\$$\$$,$(DUCKDB_RPATH)) -L$(DUCKDB_LIBDIR) -lduckdb $(adapter_libs)" \
	PG_LIB="$(PG_PKGLIBDIR)/pg_prism"

all: pg-duckdb
pg-duckdb: $(prism_prepared)
	pkg-config --print-errors --exists liblz4
ifeq ($(HOST_OS),Darwin)
	@test -f "$(lz4_static)" || { echo "Static LZ4 library not found: $(lz4_static)" >&2; exit 1; }
endif
	+$(adapter_make) all

install: install-pg-duckdb
install-pg-duckdb: pg-duckdb
	$(MKDIR_P) "$(DESTDIR)$(PG_PKGLIBDIR)/pg_prism"
	+$(adapter_make) install

uninstall: uninstall-pg-duckdb
uninstall-pg-duckdb: $(prism_prepared)
	+$(adapter_make) uninstall
	rm -f "$(DESTDIR)$(PG_PKGLIBDIR)/pg_prism/$(duckdb_shared)"
endif

endif
