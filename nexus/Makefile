# Nexus Makefile
# Document ingestion pipeline for OTTO

# Left as ?= so this still resolves to make's built-in cc, exactly as it did
# before the toolchain arrived. A command-line CC=cl overrides it regardless.
CC ?= gcc

# Every compiler difference lives in one place; see mk/toolchain.mk.
include ../mk/toolchain.mk

# Production build (with hardening).
#
# Nexus is the only library that builds with -Werror, so CC_WERROR is the
# toolchain's way of saying "this module's warning bar", not a global one.
CFLAGS = $(strip $(CC_WARN) $(CC_WERROR) $(CC_OPT) $(CC_STD) $(CC_DEFS) \
                 $(CC_PORT_DEFS) $(MINIZ_DEFS) $(CC_HARDEN))
LDFLAGS = $(strip $(LD_MATH) $(LD_PLATFORM) $(LD_PIE) $(LD_RELRO) $(LD_STACK))

# miniz and TRE come in as system headers: they are upstream code held to
# upstream's warning bar, not to the -Werror one above.
INCLUDES = -Iinclude -I../shared/include $(CC_SYSINC)../vendor/miniz \
           $(CC_SYSINC)../vendor/tre

# Debug build (with sanitizers)
DEBUG_CFLAGS = $(strip $(CC_WARN) $(CC_WERROR) $(CC_DEBUG_OPT) $(CC_STD) $(CC_DEFS) \
                       $(CC_PORT_DEFS) $(MINIZ_DEFS) -DDEBUG $(CC_SANITIZE))
DEBUG_LDFLAGS = $(LD_SANITIZE)

# Vendor code: no -Werror (upstream warnings are not our problem)
VENDOR_CFLAGS = $(strip $(CC_WARN) $(CC_OPT) $(CC_STD) $(CC_DEFS) \
                        $(CC_PORT_DEFS) $(MINIZ_DEFS) $(CC_PIE))
DEBUG_VENDOR_CFLAGS = $(strip $(CC_WARN) $(CC_DEBUG_OPT) $(CC_STD) $(CC_DEFS) \
                              $(CC_PORT_DEFS) $(MINIZ_DEFS) -DDEBUG $(CC_SANITIZE))

SRCS = src/nx_xlsx.c src/nx_pdf.c src/nx_csv.c src/nx_xform.c src/nx_slug.c src/nx_merge.c src/nx_ingest.c src/nx_compute.c src/nx_validate.c src/nx_verify.c src/nx_discover.c src/nx_emit.c src/nx_issue.c src/nx_diff.c
OBJS = $(SRCS:.c=.o)

LIB_FILE = libnexus.a

SHARED_LIB = ../shared/libshared.a
PDF2STRUC_LIB = ../shared/libsh_pdf2struc.a
VENDOR_DIR = ../vendor/miniz
TRE_DIR = ../vendor/tre

# Vendor miniz objects (ZIP support for XLSX)
MINIZ_ZIP_SRC = $(VENDOR_DIR)/miniz_zip.c
MINIZ_ZIP_OBJ = $(MINIZ_ZIP_SRC:.c=.o)

# Vendored POSIX regex. Windows has no <regex.h>, but that is not the only
# reason this is here: validation rules and transform patterns come from
# customer config, and the same rule must mean the same thing on every host.
# See vendor/tre/CLAUDE.md.
TRE_SRCS = $(TRE_DIR)/regcomp.c $(TRE_DIR)/regexec.c \
           $(TRE_DIR)/tre-mem.c $(TRE_DIR)/regerror.c
TRE_OBJS = $(TRE_SRCS:.c=.o)

# Discard objects built with different flags -- a sanitizer or debug
# build must not be left behind for a release build to reuse, and any
# MINIZ_DEFS change must invalidate vendored objects too. See mk/flagstamp.mk.
DEBUG_GOALS = debug test-asan
STAMP_ARTIFACTS = $(OBJS) $(MINIZ_ZIP_OBJ) $(TRE_OBJS) $(LIB_FILE)
STAMP_REQUIRE_DIRS = ../shared
include ../mk/flagstamp.mk

TEST_INGEST_BIN = test_ingest
TEST_XFORM_BIN = test_xform
TEST_VALIDATE_BIN = test_validate
TEST_DISCOVER_BIN = test_discover
TEST_MERGE_BIN = test_merge
TEST_EMIT_BIN = test_emit
TEST_ISSUE_BIN = test_issue
TEST_DIFF_BIN = test_diff
TEST_PIPELINE_BIN = test_pipeline
TEST_REGEX_BIN = test_regex_differential
TEST_VERIFY_BIN = test_verify

# CLI tools
NX_RUN_BIN = nx_run
NX_PDF_RUN_BIN = nx_pdf_run
NX_XFORM_RUN_BIN = nx_xform_run
NX_PIPELINE_BIN = nx_pipeline

LINK_LIBS = $(call link_lib,.,nexus) $(MINIZ_ZIP_OBJ) $(call link_lib,../shared,shared) $(LDFLAGS)
LINK_LIBS_PDF = $(call link_lib,.,nexus) $(MINIZ_ZIP_OBJ) $(call link_lib,../shared,sh_pdf2struc) $(call link_lib,../shared,shared) $(LDFLAGS)

# Run the suite under AddressSanitizer + UBSan. Same flags as `debug`, but
# it runs the tests instead of only building them.
#
# nexus had no sanitizer target, so all eleven of its suites ran
# uninstrumented everywhere. `test` already reaches all of them.
test-asan: CFLAGS = $(DEBUG_CFLAGS)
test-asan: VENDOR_CFLAGS = $(DEBUG_VENDOR_CFLAGS)
test-asan: LDFLAGS += $(DEBUG_LDFLAGS)
test-asan: clean test

# duplicateAssignExpression is suppressed everywhere. It is a `style` check,
# which this target deliberately does not enable -- cppcheck reports it
# regardless -- and on this codebase it fires on ordinary idiom: a bbox
# seeded as `min_x = p[0].x, max_x = p[0].x`, or two capacities that happen
# to start equal. Gating on it would mean rewriting correct code to look
# different.
# legacyUninitvar is suppressed. It fires once, on
# snprintf(sheets[n].name, ...) in nx_xlsx.c, reading the destination of
# an snprintf as though it were an input. `sheets` is a local array
# written before it is read -- every entry below sheet_count has been
# filled -- so this is the checker mistaking a write for a read.
# -i ../vendor: vendored code is not ours to gate on. cppcheck follows
# includes into miniz and tre and reports their uninitialised-variable and
# mbtowc findings as if they were this module's.
# Static analysis. Complements the sanitizers rather than repeating them:
# those need a path to be executed, cppcheck reads code no test reaches.
#
# The gating set is warning,performance,portability with
# --error-exitcode=1. `style` and `information` are left out deliberately --
# they report on taste and on headers cppcheck could not resolve, and
# neither should fail a build. cppcheck-all turns them on for reading.
cppcheck:
	cppcheck --enable=warning,performance,portability --suppress=missingIncludeSystem \
	  --suppress=duplicateAssignExpression \
	  --suppress=legacyUninitvar \
	  -i ../vendor \
	  -DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_ZLIB_COMPATIBLE_NAMES \
	  --error-exitcode=1 --inline-suppr --std=c11 $(INCLUDES) \
	  $(SRCS)

cppcheck-all:
	cppcheck --enable=all --suppress=missingIncludeSystem --suppress=unusedFunction \
	  -DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_ZLIB_COMPATIBLE_NAMES \
	  --std=c11 $(INCLUDES) $(SRCS)
.PHONY: all clean test lib debug tools fuzz fuzz-lib fuzz-xlsx fuzz-pdf fuzz-csv fuzz-smoke help test-asan cppcheck cppcheck-all

all: lib $(TEST_REGEX_BIN) $(TEST_INGEST_BIN) $(TEST_XFORM_BIN) $(TEST_VALIDATE_BIN) $(TEST_DISCOVER_BIN) $(TEST_MERGE_BIN) $(TEST_EMIT_BIN) $(TEST_ISSUE_BIN) $(TEST_DIFF_BIN) $(TEST_PIPELINE_BIN) $(TEST_VERIFY_BIN)

tools: $(NX_RUN_BIN) $(NX_PDF_RUN_BIN) $(NX_XFORM_RUN_BIN) $(NX_PIPELINE_BIN)

lib: $(LIB_FILE)

$(LIB_FILE): $(OBJS) $(TRE_OBJS)
	$(AR_CMD)$@ $(OBJS) $(TRE_OBJS)

src/%.o: src/%.c
	$(CC) $(CFLAGS) $(INCLUDES) -c $< $(OBJ_OUT)$@

$(SHARED_LIB):
	$(MAKE) -C ../shared lib

# miniz_zip.o may already exist from shared build, but we need it linked
$(MINIZ_ZIP_OBJ): $(MINIZ_ZIP_SRC)
	$(CC) $(VENDOR_CFLAGS) $(CC_SYSINC)$(VENDOR_DIR) -c $< $(OBJ_OUT)$@

$(TRE_DIR)/%.o: $(TRE_DIR)/%.c
	$(CC) $(VENDOR_CFLAGS) -I$(TRE_DIR) -c $< $(OBJ_OUT)$@

$(TEST_INGEST_BIN): tests/test_ingest.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(TEST_XFORM_BIN): tests/test_xform.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(TEST_VALIDATE_BIN): tests/test_validate.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(TEST_DISCOVER_BIN): tests/test_discover.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(TEST_MERGE_BIN): tests/test_merge.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(TEST_EMIT_BIN): tests/test_emit.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(TEST_ISSUE_BIN): tests/test_issue.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(TEST_DIFF_BIN): tests/test_diff.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(TEST_PIPELINE_BIN): tests/test_pipeline.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(TEST_REGEX_BIN): tests/test_regex_differential.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(TEST_VERIFY_BIN): tests/test_verify.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) -Itests $< $(LINK_LIBS) $(EXE_OUT)$@

$(NX_RUN_BIN): tools/nx_run.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) $< $(LINK_LIBS) $(EXE_OUT)$@

$(NX_PDF_RUN_BIN): tools/nx_pdf_run.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) $< $(LINK_LIBS) $(EXE_OUT)$@

$(NX_XFORM_RUN_BIN): tools/nx_xform_run.c $(LIB_FILE) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) $< $(LINK_LIBS) $(EXE_OUT)$@

$(PDF2STRUC_LIB):
	$(MAKE) -C ../shared libsh_pdf2struc.a

$(NX_PIPELINE_BIN): tools/nx_pipeline.c $(LIB_FILE) $(PDF2STRUC_LIB) $(SHARED_LIB) $(MINIZ_ZIP_OBJ)
	$(CC) $(CFLAGS) $(INCLUDES) $< $(LINK_LIBS_PDF) $(EXE_OUT)$@

test: $(TEST_REGEX_BIN) $(TEST_INGEST_BIN) $(TEST_XFORM_BIN) $(TEST_VALIDATE_BIN) $(TEST_DISCOVER_BIN) $(TEST_MERGE_BIN) $(TEST_EMIT_BIN) $(TEST_ISSUE_BIN) $(TEST_DIFF_BIN) $(TEST_PIPELINE_BIN) $(TEST_VERIFY_BIN) $(NX_PIPELINE_BIN)
	./$(TEST_REGEX_BIN)
	./$(TEST_INGEST_BIN)
	./$(TEST_XFORM_BIN)
	./$(TEST_VALIDATE_BIN)
	./$(TEST_DISCOVER_BIN)
	./$(TEST_MERGE_BIN)
	./$(TEST_EMIT_BIN)
	./$(TEST_ISSUE_BIN)
	./$(TEST_DIFF_BIN)
	./$(TEST_PIPELINE_BIN)
	./$(TEST_VERIFY_BIN)
	sh scripts/ci_reconcile_selftest.sh
	@command -v python3 >/dev/null 2>&1 || { \
		echo "nexus test-matrix needs python3 on PATH" >&2; exit 1; }
	python3 scripts/matrix_selftest.py
	python3 scripts/vrp_bundle_selftest.py
	python3 scripts/surge_request_selftest.py

# Reconciliation gate self-test: proves the schema-driven reconciler both
# passes a correct schema and CATCHES one that silently truncates data, on
# committed synthetic fixtures (client data is never committed). Needs the CLI
# tool and python3.
test-reconcile: $(NX_PIPELINE_BIN)
	sh scripts/ci_reconcile_selftest.sh

# Travel-matrix builder self-test: proves the geocoded-orders -> Surge matrix
# step keeps a strict 1:1 order<->index bijection (unique keys, split orders
# distinct, zero diagonal) on canned route data -- no graph needed (graphs are
# not committed).
#
# This used to skip when python3 was absent, which meant the Windows runners
# printed "skipping" and reported green having run none of the three. They
# pass on Windows -- all three do, verified before the runners were given
# python3 -- so the skip was hiding working tests rather than protecting
# anyone from broken ones. It now says what is missing and stops.
test-matrix:
	@command -v python3 >/dev/null 2>&1 || { \
		echo "nexus test-matrix needs python3 on PATH" >&2; exit 1; }
	python3 scripts/matrix_selftest.py
	python3 scripts/vrp_bundle_selftest.py
	python3 scripts/surge_request_selftest.py

debug: CFLAGS = $(DEBUG_CFLAGS)
debug: VENDOR_CFLAGS = $(DEBUG_VENDOR_CFLAGS)
debug: LDFLAGS = $(strip $(LD_MATH) $(LD_PLATFORM) $(DEBUG_LDFLAGS))
debug: clean all

# Fuzzing build (requires clang with libFuzzer)
FUZZ_CC = clang
FUZZ_CFLAGS = -fsanitize=fuzzer,address,undefined -g -O1 -std=c11 -D_GNU_SOURCE $(MINIZ_DEFS)
# -ld_classic is a macOS linker flag, needed there for Homebrew LLVM. It was
# set unconditionally, so on Linux -- the only platform where these fuzzers
# can actually be built and run in CI -- GNU ld read it as "link the library
# d_classic" and the link failed. Apply it only where it means anything.
FUZZ_UNAME := $(shell uname -s 2>/dev/null)
ifeq ($(FUZZ_UNAME),Darwin)
FUZZ_LDFLAGS = -Wl,-ld_classic
else
FUZZ_LDFLAGS =
endif
FUZZ_LIB = libnexus_fuzz.a
FUZZ_LINK = -L. -lnexus_fuzz $(MINIZ_ZIP_OBJ) -L../shared -lshared -lm

fuzz: fuzz-xlsx fuzz-pdf fuzz-csv

fuzz-lib:
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(INCLUDES) -c $(SRCS)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -I$(TRE_DIR) -c $(TRE_SRCS)
	# $(OBJS) is src/*.o but -c without -o wrote them to the current
	# directory, so this archived whatever the ordinary build had left in
	# src/ -- un-instrumented. The TRE half already used $(notdir); the
	# nexus half did not.
	ar rcs $(FUZZ_LIB) $(notdir $(OBJS)) $(notdir $(TRE_OBJS))
	$(MAKE) -C ../shared CC=$(FUZZ_CC) CFLAGS="$(FUZZ_CFLAGS)" clean lib
	$(FUZZ_CC) $(FUZZ_CFLAGS) -isystem $(VENDOR_DIR) -c $(MINIZ_ZIP_SRC) -o $(MINIZ_ZIP_OBJ)

fuzz-xlsx: fuzz-lib
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(FUZZ_LDFLAGS) $(INCLUDES) tests/fuzz/fuzz_xlsx.c \
		$(FUZZ_LINK) -o fuzz_xlsx
	@echo "Run: ./fuzz_xlsx tests/fuzz/corpus_xlsx/ -max_len=1000000 -max_total_time=60"

fuzz-pdf: fuzz-lib
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(FUZZ_LDFLAGS) $(INCLUDES) tests/fuzz/fuzz_pdf.c \
		$(FUZZ_LINK) -o fuzz_pdf
	@echo "Run: ./fuzz_pdf tests/fuzz/corpus_pdf/ -max_len=1000000 -max_total_time=60"

fuzz-csv: fuzz-lib
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(FUZZ_LDFLAGS) $(INCLUDES) tests/fuzz/fuzz_csv.c \
		$(FUZZ_LINK) -o fuzz_csv
	@echo "Run: ./fuzz_csv tests/fuzz/corpus_csv/ -max_len=1000000 -max_total_time=60"

FUZZ_SMOKE_SECONDS ?= 30
FUZZ_WORK ?= build/fuzz-corpus
# A bounded run over the committed seed corpora, for CI. The first directory
# is where libFuzzer writes what it finds; the seeds after it are read only.
# Passing the seeds alone would make libFuzzer write its discoveries back
# into them, which turns a curated seed set into noise.
#
# Short on purpose: this keeps the harnesses building and catches shallow
# regressions on every push. It is not a fuzzing campaign.
fuzz-smoke: fuzz
	@mkdir -p $(FUZZ_WORK)/xlsx $(FUZZ_WORK)/pdf $(FUZZ_WORK)/csv
	./fuzz_xlsx $(FUZZ_WORK)/xlsx tests/fuzz/corpus_xlsx/ \
		-max_total_time=$(FUZZ_SMOKE_SECONDS) -max_len=1000000 -print_final_stats=1
	./fuzz_pdf $(FUZZ_WORK)/pdf tests/fuzz/corpus_pdf/ \
		-max_total_time=$(FUZZ_SMOKE_SECONDS) -max_len=1000000 -print_final_stats=1
	./fuzz_csv $(FUZZ_WORK)/csv tests/fuzz/corpus_csv/ \
		-max_total_time=$(FUZZ_SMOKE_SECONDS) -max_len=1000000 -print_final_stats=1

clean:
	rm -f $(BUILD_STAMP)
	rm -f $(OBJS) $(TRE_OBJS) $(LIB_FILE) $(FUZZ_LIB) fuzz_xlsx fuzz_pdf fuzz_csv $(MINIZ_ZIP_OBJ)
	rm -f $(notdir $(OBJS)) $(notdir $(TRE_OBJS))
	rm -f $(TEST_INGEST_BIN) $(TEST_XFORM_BIN) $(TEST_VALIDATE_BIN) $(TEST_DISCOVER_BIN) $(TEST_MERGE_BIN) $(TEST_EMIT_BIN) $(TEST_ISSUE_BIN) $(TEST_DIFF_BIN) $(TEST_PIPELINE_BIN) $(TEST_REGEX_BIN) $(TEST_VERIFY_BIN) $(NX_RUN_BIN) $(NX_PDF_RUN_BIN) $(NX_XFORM_RUN_BIN) $(NX_PIPELINE_BIN)

help:
	@echo "Nexus Build System"
	@echo ""
	@echo "Targets:"
	@echo "  all      - Build library and tests (default)"
	@echo "  lib      - Build static library (libnexus.a)"
	@echo "  tools    - Build CLI tools (nx_run, nx_pdf_run, nx_pipeline)"
	@echo "  test     - Build and run tests"
	@echo "  debug    - Build with sanitizers"
	@echo "  clean    - Remove build artifacts"
