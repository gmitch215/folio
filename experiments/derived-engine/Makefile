CC ?= gcc
BUILD := $(CURDIR)/build
UNAME_M := $(shell uname -m)
ifeq ($(UNAME_M),x86_64)
ARCH ?= -march=x86-64-v3
else
ARCH ?=
endif
OPT ?= -O2 -g
TEST_PREFIX ?= $(BUILD)/prefix
OSSL_CFLAGS := $(shell pkg-config --cflags openssl 2>/dev/null)
OSSL_LIBS := $(shell pkg-config --libs openssl 2>/dev/null || echo -lcrypto)

VENDOR_INC := -isystem vendor/zstd/lib -isystem vendor/cjson -isystem vendor/yaml -isystem vendor/sqlite
XCFLAGS ?=
NOR2 := env -u CLOUDFLARE_ACCOUNT_ID -u CLOUDFLARE_R2_KEY_ID -u CLOUDFLARE_R2_SECRET_ACCESS_KEY -u CLOUDFLARE_API_TOKEN
SRC_INC := $(addprefix -iquote ,$(wildcard src/*/))
COMMON := $(SRC_INC) -iquote tests/support $(VENDOR_INC) -std=c17 $(OPT) $(ARCH) -Wall -Wextra -Wno-format-truncation -pthread -D_GNU_SOURCE $(OSSL_CFLAGS) $(XCFLAGS)
VENDOR_FLAGS := -std=gnu17 $(OPT) $(ARCH) -w -pthread
LDLIBS := $(OSSL_LIBS) -lpthread -lm

SRC := $(sort $(wildcard src/*/*.c))
TEST_SRC := $(sort $(wildcard tests/*/test_*.c))
vpath %.c $(sort $(dir $(SRC) $(TEST_SRC)))
BASE := $(notdir $(SRC:.c=))
OBJ := $(addprefix $(BUILD)/obj/,$(BASE:=.o))
TOBJ := $(addprefix $(BUILD)/test/,$(BASE:=.o))
AOBJ := $(addprefix $(BUILD)/asan/,$(BASE:=.o))

# the core tests link every lane's real objects (stubs.o is weak, so a real object wins)
CORE_TOBJ := $(filter-out $(BUILD)/test/main.o,$(TOBJ))
CORE_AOBJ := $(filter-out $(BUILD)/asan/main.o,$(AOBJ))
CORE_TESTS := test_db test_ctl test_sched test_govern test_util test_safeio test_stages test_import test_codec2

# vendored sources, built once into build/vendor
SQLITE_DEFS := -DSQLITE_DEFAULT_FILE_PERMISSIONS=0664 -DSQLITE_THREADSAFE=1 -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1 -DSQLITE_OMIT_LOAD_EXTENSION
ZSTD_SRC := $(wildcard vendor/zstd/lib/common/*.c vendor/zstd/lib/compress/*.c \
	vendor/zstd/lib/decompress/*.c vendor/zstd/lib/dictBuilder/*.c)
YAML_DEFS := -DYAML_VERSION_MAJOR=0 -DYAML_VERSION_MINOR=2 -DYAML_VERSION_PATCH=5 \
	-DYAML_VERSION_STRING=\"0.2.5\"
YAML_SRC := $(filter-out %/yaml_private.h,$(wildcard vendor/yaml/*.c))
ZSTD_OBJ := $(foreach f,$(ZSTD_SRC),$(BUILD)/vendor/zstd_$(subst /,_,$(patsubst vendor/zstd/lib/%.c,%,$(f))).o)
VENDOR_OBJ := $(BUILD)/vendor/sqlite3.o $(BUILD)/vendor/cJSON.o $(ZSTD_OBJ) \
	$(patsubst vendor/yaml/%.c,$(BUILD)/vendor/yaml_%.o,$(YAML_SRC))

# CUDA=1 adds cuda/*.cu; without it stubs.c supplies the GPU entry points
CUDA ?= 0
ifeq ($(CUDA),1)
NVCC ?= /usr/bin/nvcc
NVFLAGS ?= -arch=sm_89 -O2 -allow-unsupported-compiler -Xcompiler -fPIC
CU_SRC := $(sort $(wildcard cuda/*.cu))
CU_OBJ := $(patsubst cuda/%.cu,$(BUILD)/cuda/%.o,$(CU_SRC))
OBJ += $(CU_OBJ)
LDLIBS += -L/usr/lib/x86_64-linux-gnu -L/usr/local/cuda/lib64 -lcudart_static -ldl -lrt -lstdc++
endif

.PHONY: all test test-all test-slow asan clean vendor
all: $(BUILD)/derived

$(BUILD)/derived: $(OBJ) $(VENDOR_OBJ)
	$(CC) -o $@ $^ $(LDLIBS)

$(BUILD)/derived-test: $(TOBJ) $(VENDOR_OBJ)
	$(CC) -o $@ $^ $(LDLIBS)

$(BUILD)/obj/%.o: %.c | $(BUILD)/obj
	$(CC) $(COMMON) -MMD -c -o $@ $<

$(BUILD)/test/%.o: %.c | $(BUILD)/test
	$(CC) $(COMMON) -DDM_TEST -DDM_TEST_PREFIX=\"$(TEST_PREFIX)\" -MMD -c -o $@ $<

$(BUILD)/asan/%.o: %.c | $(BUILD)/asan
	$(CC) $(COMMON) -fsanitize=address,undefined -fno-omit-frame-pointer \
		-DDM_TEST -DDM_TEST_PREFIX=\"$(TEST_PREFIX)\" -MMD -c -o $@ $<

$(BUILD)/cuda/%.o: cuda/%.cu | $(BUILD)/cuda
	$(NVCC) $(NVFLAGS) $(addprefix -I,$(wildcard src/*/)) -c -o $@ $<

$(BUILD)/vendor/sqlite3.o: vendor/sqlite/sqlite3.c | $(BUILD)/vendor
	$(CC) $(VENDOR_FLAGS) $(SQLITE_DEFS) -c -o $@ $<

$(BUILD)/vendor/cJSON.o: vendor/cjson/cJSON.c | $(BUILD)/vendor
	$(CC) $(VENDOR_FLAGS) -c -o $@ $<

$(BUILD)/vendor/yaml_%.o: vendor/yaml/%.c | $(BUILD)/vendor
	$(CC) $(VENDOR_FLAGS) $(YAML_DEFS) -Ivendor/yaml -c -o $@ $<

define ZSTD_RULE
$(BUILD)/vendor/zstd_$(subst /,_,$(patsubst vendor/zstd/lib/%.c,%,$(1))).o: $(1) | $(BUILD)/vendor
	$$(CC) $$(VENDOR_FLAGS) -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0 -DZSTD_MULTITHREAD -Ivendor/zstd/lib \
		-Ivendor/zstd/lib/common -c -o $$@ $$<
endef
$(foreach f,$(ZSTD_SRC),$(eval $(call ZSTD_RULE,$(f))))
vendor: $(VENDOR_OBJ)

$(BUILD)/obj $(BUILD)/test $(BUILD)/asan $(BUILD)/vendor $(BUILD)/cuda $(BUILD)/tests $(BUILD)/asan-tests:
	mkdir -p $@

$(BUILD)/tests/%: %.c $(CORE_TOBJ) $(VENDOR_OBJ) | $(BUILD)/tests
	$(CC) $(COMMON) -DDM_TEST -DDM_TEST_PREFIX=\"$(TEST_PREFIX)\" -iquote src -o $@ $< $(CORE_TOBJ) \
		$(VENDOR_OBJ) $(LDLIBS)

$(BUILD)/asan-tests/%: %.c $(CORE_AOBJ) $(VENDOR_OBJ) | $(BUILD)/asan-tests
	$(CC) $(COMMON) -fsanitize=address,undefined -fno-omit-frame-pointer -DDM_TEST \
		-DDM_TEST_PREFIX=\"$(TEST_PREFIX)\" -iquote src -o $@ $< $(CORE_AOBJ) $(VENDOR_OBJ) $(LDLIBS)

test: $(patsubst %,$(BUILD)/tests/%,$(CORE_TESTS))
	@for t in $^; do $(NOR2) $$t || exit 1; done

# every tests/test_*.c against every object that exists (other lanes' tests); runs them all and
# lists the failures at the end
test-all: $(BUILD)/derived-test $(CU_OBJ) | $(BUILD)/tests
	@fail=""; for f in $(TEST_SRC); do n=$${f%.c}; n=$${n##*/}; \
		if [ $$n = test_screen ] && [ "$(CUDA)" = 0 ]; then echo "$$n: skipped (needs CUDA=1)"; continue; fi; \
		objs="$(CORE_TOBJ)"; for s in $$(grep -o '"\.\./\.\./src/[a-z_0-9/]*\.c"' $$f | tr -d '"'); do \
			o=$${s##*/}; objs=$$(printf '%s\n' $$objs | grep -v "/$${o%.c}\.o$$"); done; \
		[ $$n = test_screen ] && objs="$$objs $(CU_OBJ)"; \
		$(CC) $(COMMON) -DDM_TEST -DDM_TEST_PREFIX=\"$(TEST_PREFIX)\" -iquote src -o $(BUILD)/tests/$$n \
		$$f $$objs $(VENDOR_OBJ) $(LDLIBS) && $(NOR2) $(BUILD)/tests/$$n || fail="$$fail $$n"; done; \
		if [ -n "$$fail" ]; then echo "FAILED:$$fail"; exit 1; fi; echo "test-all: every suite passed"

asan: $(patsubst %,$(BUILD)/asan-tests/%,$(CORE_TESTS))
	@for t in $^; do $(NOR2) ASAN_OPTIONS=detect_leaks=1 $$t || exit 1; done

test-slow: $(BUILD)/derived-test
	$(NOR2) DERIVED_BIN=$(BUILD)/derived-test sh tests/e2e_daemon.sh

clean:
	@test -n "$(BUILD)" && rm -rf -- "$(BUILD)"

-include $(wildcard $(BUILD)/obj/*.d $(BUILD)/test/*.d $(BUILD)/asan/*.d)
