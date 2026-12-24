# The desktop build that counts how often every branch of the translated code runs (tools/train.sh).
# The flags and the idea come from DestroyAllHumans2-Vita's DAH2_CLANG_TRAIN (MIT): clang's profiles
# go by function name and control flow, so the counts serve the Vita's build of the same code.
cmake_minimum_required(VERSION 3.20)
project(fifastreet_train C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
set(PORT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(VITA ${PORT}/vita CACHE PATH "Vita tree the headers come from")
set(GENERATED_DIR "" CACHE PATH "Output of gen.py")
set(XBOXRECOMP_DIR "$ENV{HOME}/src/xboxrecomp" CACHE PATH "xboxrecomp clone")
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

# No vectorizing: it would join accesses to emulated registers
file(GLOB GENERATED ${GENERATED_DIR}/recomp_*.c)
add_library(game OBJECT ${GENERATED})
target_include_directories(game PRIVATE inc ${GENERATED_DIR} ${VITA}/inc)
target_compile_options(game PRIVATE -w -O1 -fno-vectorize -fno-slp-vectorize -fno-strict-aliasing -fno-math-errno -fsigned-char -fwrapv
	-DRECOMP_MEM_PLAIN -DRECOMP_VITA_SHAPE -DRECOMP_NO_PROF_HOOKS)
# -DCHECK=ON: no counters, optimised as for the Vita with the profile in PGO, to see that LTO breaks nothing
option(CHECK "" OFF)
set(PGO "" CACHE FILEPATH "")
if(CHECK)
	set(LINK -fuse-ld=lld)
	target_compile_options(game PRIVATE -O2)
	if(PGO)
		target_compile_options(game PRIVATE -flto=thin -fprofile-instr-use=${PGO} -mllvm -pgso=false)
		list(APPEND LINK -flto=thin -Wl,--thinlto-jobs=3 -Wl,-mllvm,-pgso=false -Wl,-mllvm,-vectorize-slp=false -Wl,-mllvm,-vectorize-loops=false)
	endif()
else()
	set(LINK -fprofile-instr-generate -fprofile-continuous)
	target_compile_options(game PRIVATE ${LINK})
endif()

set(GPU ${PORT}/pc/gpu/nv2a_pb_exec.c ${PORT}/pc/gpu/nv2a_vsh_interp.c ${PORT}/pc/gpu/nv2a_combiner.c)
set_source_files_properties(${GPU} PROPERTIES COMPILE_OPTIONS "-w;-O2")
add_executable(fifastreet-train ${PORT}/pc/src/main.c ${PORT}/pc/src/recomp_manual.c host.c ${GPU} $<TARGET_OBJECTS:game>)
target_include_directories(fifastreet-train PRIVATE ${PORT}/pc/gpu ${PORT}/pc/src ${XBOXRECOMP_DIR}/include ${XBOXRECOMP_DIR}/src ${XBOXRECOMP_DIR}/src/kernel)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)
pkg_check_modules(EPOXY REQUIRED epoxy)
target_link_libraries(fifastreet-train PRIVATE -Wl,--start-group xboxrecomp -Wl,--end-group ${SDL2_LIBRARIES} ${EPOXY_LIBRARIES} GL m pthread dl rt)
target_link_options(fifastreet-train PRIVATE -rdynamic ${LINK})
