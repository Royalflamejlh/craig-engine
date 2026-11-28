##
# Compilers and Project Setup
##

L_CC = clang
W_CC = x86_64-w64-mingw32-gcc
SRC  = $(wildcard *.c bitboard/*.c tests/*.c nnue/*.c)
EXE  = craig

CLANG_TIDY ?= C:/msys64/mingw64/bin/clang-tidy.exe

##
# Libraries
##

LIBS += -lm -lpthread
L_LIBS += $(LIBS)
W_LIBS += $(LIBS) -static-libgcc -static-libstdc++

##
# Object Files
##

L_DOBJS = $(SRC:.c=.ld.o)
L_ROBJS = $(SRC:.c=.lr.o)
L_POBJS = $(SRC:.c=.lp.o)
W_DOBJS = $(SRC:.c=.wd.o)
W_ROBJS = $(SRC:.c=.wr.o)

##
# Compilation Flags
##

WRN_FLAGS = -std=gnu11 -Wall -Wextra -Wshadow -Winline -Wno-format-security
# Track header dependencies so struct changes rebuild every user
DEP_FLAGS = -MMD -MP
SAN_FLAGS = -fsanitize=address -fno-omit-frame-pointer -fsanitize=undefined -fsanitize=nullability -fsanitize=integer

L_FLAGS = -march=native

DFLAGS = -O0 $(WRN_FLAGS) -g -gdwarf-2 -DVERBOSE -DDEBUG -DDEBUG_PRINT -DRUN_TEST
RFLAGS = -O3 $(WRN_FLAGS) -Ofast -funroll-loops -flto -finline-functions -fomit-frame-pointer
PFLAGS = -O3 $(WRN_FLAGS) -pg -Ofast -funroll-loops -flto -fno-inline -march=native -D__PROFILE


##
# Build Targets for Linux
##

l_debug: $(L_DOBJS)
	$(L_CC) $(L_DOBJS) $(L_LIBS) $(DFLAGS) $(L_FLAGS) $(SAN_FLAGS) -o $(EXE)-debug.engine

l_release: $(L_ROBJS)
	$(L_CC) $(L_ROBJS) $(L_LIBS) $(RFLAGS) $(L_FLAGS) -o $(EXE).engine

l_profile: $(L_POBJS)
	$(L_CC) $(L_POBJS) $(L_LIBS) $(PFLAGS) $(L_FLAGS) -o $(EXE)-prof.engine

%.ld.o: %.c
	$(L_CC) $(DFLAGS) $(DEP_FLAGS) $(L_FLAGS) $(SAN_FLAGS) -c $< -o $@

%.lr.o: %.c
	$(L_CC) $(RFLAGS) $(DEP_FLAGS) $(L_FLAGS) -c $< -o $@

%.lp.o: %.c
	$(L_CC) $(PFLAGS) $(DEP_FLAGS) $(L_FLAGS) -c $< -o $@

-include $(L_DOBJS:.o=.d) $(L_ROBJS:.o=.d) $(L_POBJS:.o=.d)
##
# Build Targets for Windows
##

w_debug: $(W_DOBJS)
	$(W_CC) $(W_DOBJS) $(W_LIBS) $(DFLAGS) -o $(EXE)-debug.exe

w_release: $(W_ROBJS)
	$(W_CC) $(W_ROBJS) $(W_LIBS) $(RFLAGS) -o $(EXE).exe

%.wd.o: %.c
	$(W_CC) $(DFLAGS) -c $< -o $@

%.wr.o: %.c
	$(W_CC) $(RFLAGS) -c $< -o $@

# --- Static analysis helpers (Windows) ---

# 1) GCC built-in static analyzer:
W_AFLAGS = $(DFLAGS) -fanalyzer
W_AOBJS  = $(SRC:.c=.wa.o)

w_analyze_gcc: $(W_AOBJS)
	@echo "GCC analyzer compile complete."

%.wa.o: %.c
	$(W_CC) $(W_AFLAGS) -c $< -o $@

# 2) clang-tidy (optional) — needs compile_commands.json
#    We'll generate it with 'compiledb'.
compile_commands.json:
	compiledb make w_debug

tidy: compile_commands.json
	"$(CLANG_TIDY)" -p=compile_commands.json $(SRC) -- -fdiagnostics-absolute-paths

##
# General
##
linux: l_debug l_release l_profile

windows: w_debug w_release

debug: l_debug w_debug

profile: l_profile

release: l_release w_release

all: linux windows

clean:
	rm -f *.engine *.exe *.ld.o *.lr.o *.lp.o *.wd.o *.wr.o *.out *.wp.o *.d
	rm -f ./bitboard/*.ld.o ./bitboard/*.lr.o ./bitboard/*.lp.o ./bitboard/*.wd.o ./bitboard/*.wr.o ./bitboard/*.wp.o ./bitboard/*.d
	rm -f ./tests/*.ld.o ./tests/*.lr.o ./tests/*.lp.o ./tests/*.wd.o ./tests/*.wr.o ./tests/*.wp.o ./tests/*.d
	rm -f ./nnue/*.ld.o ./nnue/*.lr.o ./nnue/*.lp.o ./nnue/*.wd.o ./nnue/*.wr.o ./nnue/*.wp.o ./nnue/*.d