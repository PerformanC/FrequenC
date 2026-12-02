CC ?= clang

# FrequenC Runtime Options
PORT = 8888# Port that FrequenC will listen on.
AUTHORIZATION = youshallnotpass# Authorization header for the server. Secure it with a strong password.
AUDIO_QUALITY = 1# Audio quality. 1 = Best, 2 = Good, 3 = Normal, 4 = Bad, 5 = Worst.

# Experiments
TCPLIMITS_EXPERIMENTAL_SAVE_MEMORY = 1 # Save memory by using a lower layers limits instead of the TCP limit itself. 

# Security
# CSOCKET_SECURE = 1 # Secure the connection with SSL/TLS.
# CSOCKET_KEY = "key.pem" # SSL/TLS key.
# CSOCKET_CERT = "cert.pem" # SSL/TLS certificate.
ALLOW_UNSECURE_RANDOM = 0# Only use this for unsupported platforms.

# SSL/TLS
OPENSSL=1
WOLFSSL=2

PCLL_SSL_LIBRARY = $(OPENSSL)# The SSL/TLS library that is used by FrequenC.
SSL_FLAGS = $(if $(filter $(PCLL_SSL_LIBRARY),$(OPENSSL)),-lssl -lcrypto,) $(if $(filter $(PCLL_SSL_LIBRARY),$(WOLFSSL)),-lwolfssl,)# SSL/TLS flags.

# Development
HARDCODED_SESSION_ID = 0# Hardcoded session ID for debugging purposes.

# Github Actions
GITHUB_COMMIT_SHA ?= unknown# The commit hash that the build was made on.
GITHUB_BRANCH ?= unknown# The branch that the commit was made on.

SRC_DIR = lib external sources containers codecs
OBJ_DIR = obj

DAVE_BUILD ?= build/dave

CFLAGS ?= -D_POSIX_C_SOURCE=199309L -Iinclude -Iexternal -Isources -Icontainers -Icodecs -Iexternal/libdave/cpp/includes -std=c99 -O3 -ffast-math -march=native -fno-signed-zeros

ifeq ($(CC),gcc)
	CFLAGS += -fanalyzer -Wno-analyzer-fd-leak -flto -Wpedantic -Wall -Wextra -Werror -Wformat -Wuninitialized -Wshadow -Wno-stringop-overread -Wl,--strip-all
else ifeq ($(CC),clang)
	CFLAGS += -Wpedantic -Wall -Wextra -Werror -Wformat -Wuninitialized -Wshadow -flto=thin -Xclang -fmerge-functions
else ifeq ($(CC),zig cc)
	CFLAGS += -flto=thin -Wpedantic -Wall -Wextra -Werror -Wformat -Wuninitialized -Wshadow -Wl,--strip-all
else
	CFLAGS += -Wpedantic -Wall -Wextra -Werror -Wformat -Wuninitialized -Wshadow -Wno-stringop-overread -Wl,--strip-all
endif

LDFLAGS ?= -Wl,-s

ifeq ($(OS),Windows_NT)
	LDFLAGS += -lwsock32
else
	LDFLAGS += -pthread
endif

OPTIONS = -DPORT=$(PORT) -DAUTHORIZATION=\"$(AUTHORIZATION)\" -DALLOW_UNSECURE_RANDOM=$(ALLOW_UNSECURE_RANDOM) $(if $(CSOCKET_SECURE),-DCSOCKET_SECURE -DCSOCKET_KEY=\"$(CSOCKET_KEY)\" -DCSOCKET_CERT=\"$(CSOCKET_CERT)\",) $(if $(TCPLIMITS_EXPERIMENTAL_SAVE_MEMORY),-DTCPLIMITS_EXPERIMENTAL_SAVE_MEMORY,) -DHARDCODED_SESSION_ID=$(HARDCODED_SESSION_ID) -DGITHUB_COMMIT_SHA=\"$(GITHUB_COMMIT_SHA)\" -DGITHUB_BRANCH=\"$(GITHUB_BRANCH)\" -DPCLL_SSL_LIBRARY=$(PCLL_SSL_LIBRARY) -DAUDIO_QUALITY=$(AUDIO_QUALITY)

MLSPP_LIBS = $(wildcard $(DAVE_BUILD)/mlspp-install/lib/*.a)
DAVE_LIBS = -Wl,--start-group $(DAVE_BUILD)/libdave.a $(MLSPP_LIBS) -Wl,--end-group -lstdc++

SRCS = $(foreach dir,$(SRC_DIR),$(wildcard $(dir)/*.c))
OBJS = $(patsubst %.c,$(OBJ_DIR)/%.o,$(notdir $(SRCS)))

FrequenC: $(OBJS) $(DAVE_BUILD)/libdave.a
	$(CC) $(OBJS) -o $@ $(CFLAGS) $(OPTIONS) $(LDFLAGS) $(SSL_FLAGS) $(DAVE_LIBS)

$(OBJ_DIR)/%.o: lib/%.c | $(OBJ_DIR)
	$(CC) -c $< -o $@ $(CFLAGS) $(OPTIONS)

$(OBJ_DIR)/%.o: external/%.c | $(OBJ_DIR)
	$(CC) -c $< -o $@ $(CFLAGS) $(OPTIONS)

$(OBJ_DIR)/%.o: sources/%.c | $(OBJ_DIR)
	$(CC) -c $< -o $@ $(CFLAGS) $(OPTIONS)

$(OBJ_DIR)/%.o: containers/%.c | $(OBJ_DIR)
	$(CC) -c $< -o $@ $(CFLAGS) $(OPTIONS)

$(OBJ_DIR)/%.o: codecs/%.c | $(OBJ_DIR)
	$(CC) -c $< -o $@ $(CFLAGS) $(OPTIONS)

$(OBJ_DIR):
	mkdir -p $@

# INFO: We have to silence warnings for the vendored libraries because some have false positives with newer compilers. We don't want to fix those because they are not our code.
$(DAVE_BUILD)/mlspp-install/lib/libmlspp.a:
	cmake -S external/mlspp -B $(DAVE_BUILD)/mlspp -GNinja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=-w -Dnlohmann_json_DIR=$(CURDIR)/external/nlohmann -DMLS_CXX_NAMESPACE=mlspp -DDISABLE_GREASE=ON
	cmake --build $(DAVE_BUILD)/mlspp
	cmake --install $(DAVE_BUILD)/mlspp --prefix $(DAVE_BUILD)/mlspp-install

$(DAVE_BUILD)/libdave.a: $(DAVE_BUILD)/mlspp-install/lib/libmlspp.a
	cmake -S external/libdave/cpp -B $(DAVE_BUILD)/dave -GNinja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=-w -Dnlohmann_json_DIR=$(CURDIR)/external/nlohmann -DMLSPP_DIR=$(CURDIR)/$(DAVE_BUILD)/mlspp-install/lib/cmake/mlspp
	cmake --build $(DAVE_BUILD)/dave --target libdave
	cp $(DAVE_BUILD)/dave/libdave.a $@

debug: CFLAGS=-g -O0 -march=native
debug: FrequenC

.PHONY: clean
clean:
	rm -rf FrequenC $(OBJ_DIR) $(DAVE_BUILD)
