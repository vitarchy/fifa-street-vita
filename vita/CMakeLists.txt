# FIFA Street (Xbox) for the PS Vita. Derived from DestroyAllHumans2-Vita's build (MIT).
cmake_minimum_required(VERSION 3.20)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
	set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
endif()
project(fifastreet_vita C)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "FIFA Street")
set(VITA_TITLEID "FIFS00001")
set(VITA_VERSION "01.10")
# Extended memory mode, as the reference port
set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")

set(XR ${CMAKE_CURRENT_SOURCE_DIR}/ext)
# The port's own vitaGL: its library and the folder of its vitaGL.h
set(VITAGL_LIB ${CMAKE_CURRENT_SOURCE_DIR}/vitagl/libvitaGL.a CACHE FILEPATH "")
set(VITAGL_INC inc/vgl CACHE PATH "")
set(INCLUDES ${VITAGL_INC} inc src ${XR}/include ${XR}/src ${XR}/src/kernel ${XR}/src/platform)
# r9 holds the guest register file in every translation unit
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu11 -ffixed-r9 -DRECOMP_CTX_REG -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DDAH2_RELEASE -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb -fno-strict-aliasing -fsigned-char -fno-math-errno -DRECOMP_MEM_PLAIN")

# GCC 15 needs over two minutes per generated file, clang about nine seconds
set(GEN_DIR ${CMAKE_CURRENT_SOURCE_DIR}/gen-vita CACHE PATH "Output of tools/postgen.py")
file(GLOB GENERATED ${GEN_DIR}/recomp_*.c)
add_library(game OBJECT ${GENERATED})
target_include_directories(game PRIVATE ${GEN_DIR} ${INCLUDES})
# The game's own code finds its memory with a mask (dah2_recomp_types.h). From 0x2491E0 on it is the Xbox libraries, which
# also use the chips' registers: those keep the table
option(ONE_BLOCK "" ON)
if(ONE_BLOCK)
	target_compile_definitions(game PRIVATE RECOMP_ONE_BLOCK)
endif()
set(LIBRARIES ${GENERATED})
set(TABLE "4[89]|5[0-9]" CACHE STRING "")
list(FILTER LIBRARIES INCLUDE REGEX "/recomp_00(${TABLE})\\.c$")
set_source_files_properties(${LIBRARIES} PROPERTIES COMPILE_DEFINITIONS RECOMP_BIAS_TABLE)
# LTO=ON: the translated code is optimised as a whole, then linked like any other object.
# PGO=<file>: with the counts of a desktop run (tools/train.sh). Both as DestroyAllHumans2-Vita does (MIT)
option(LTO "" OFF)
set(PGO "" CACHE FILEPATH "clang profile (llvm-profdata) for the translated code")
if(LTO)
	set(GEN_LTO 1)
else()
	set(GEN_LTO 0)
endif()
# The checks of a PROFILE build are branches the counts know nothing about
if(PGO)
	target_compile_definitions(game PRIVATE RECOMP_NO_CHECKS)
	set_source_files_properties(${GENERATED} PROPERTIES OBJECT_DEPENDS "${PGO}")
endif()
# FLOAT_ALIGNED=ON, an experiment: every float of the title read and written as if on 4 bytes (it faults on one that is not)
option(FLOAT_ALIGNED "" OFF)
if(FLOAT_ALIGNED)
	target_compile_definitions(game PRIVATE FIFS_FLOAT_ALIGNED)
endif()
set_target_properties(game PROPERTIES C_COMPILER_LAUNCHER "${CMAKE_COMMAND};-E;env;DAH2_CLANG=clang;DAH2_CLANG_LTO=${GEN_LTO};DAH2_CLANG_PROFILE=${PGO};bash;${CMAKE_CURRENT_SOURCE_DIR}/tools/clang-gen-cc.sh")
set(GAME $<TARGET_OBJECTS:game>)
if(LTO)
	set(GAME ${CMAKE_CURRENT_BINARY_DIR}/game_lto.o)
	set(LTO_FLAGS -mllvm -meabi=gnu)
	if(PGO)
		list(APPEND LTO_FLAGS -mllvm -pgso=false)
	endif()
	add_custom_command(OUTPUT ${GAME}
		COMMAND ld.lld -r --lto-O2 --thinlto-jobs=3 ${LTO_FLAGS} -o ${GAME} $<TARGET_OBJECTS:game>
		DEPENDS $<TARGET_OBJECTS:game> COMMAND_EXPAND_LISTS VERBATIM)
	set_source_files_properties(${GAME} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
	# The busiest functions side by side (tools/order.py)
	set(ORDER ${CMAKE_CURRENT_SOURCE_DIR}/pgo/order.txt)
	if(PGO AND EXISTS ${ORDER})
		set(SORTED ${CMAKE_CURRENT_BINARY_DIR}/game_sorted.o)
		add_custom_command(OUTPUT ${SORTED} COMMAND ${CMAKE_OBJCOPY} @${ORDER} ${GAME} ${SORTED} DEPENDS ${GAME} ${ORDER} VERBATIM)
		set(GAME ${SORTED})
		set_source_files_properties(${GAME} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
	endif()
endif()

file(GLOB HOST src/*.c)
# Native versions of the game's hottest functions (NATIVE=native,d3d,dpad), the same as in tools/postgen.py
set(NATIVE "" CACHE STRING "")
string(REPLACE "," ";" NATIVE_FILES "${NATIVE}")
foreach(f native d3d dpad)
	if(NOT f IN_LIST NATIVE_FILES)
		list(FILTER HOST EXCLUDE REGEX "/${f}\\.c$")
	endif()
endforeach()
set(KERNEL kernel_path.c kernel_pool.c kernel_rtl.c kernel_memory.c kernel_file.c
	kernel_thread.c kernel_sync.c kernel_hal.c kernel_xbox.c kernel_ob.c
	kernel_io.c kernel_crypto.c kernel_thunks.c kernel_bridge.c
	xbox_memory_layout.c guest_vmem.c icall_feedback.c recomp_trace.c
	nv2a_pb_scan.c nv2a_pb_exec.c nv2a_vsh_interp.c nv2a_combiner.c nv2a_glq.c)
list(TRANSFORM KERNEL PREPEND ${XR}/src/kernel/)
add_executable(fifastreet ${HOST} ${KERNEL} ${XR}/src/platform/win32_compat.c ${XR}/src/platform/recomp_hostctx.c ${GAME})
target_compile_options(fifastreet PRIVATE -w -O2 -g)	# -g: source lines for tools/pc.py, not in the eboot
# HOST_OPT: the optimisation level of the executor of the GPU's commands, the port's hottest code of its own
# (the whole port at -O3 leaves vita-elf-create without room at the end of the code segment)
set(HOST_OPT "-O2" CACHE STRING "")
set_source_files_properties(${XR}/src/kernel/nv2a_pb_exec.c ${XR}/src/kernel/nv2a_glq.c ${XR}/src/kernel/nv2a_vsh_interp.c src/vita_gpu.c
	PROPERTIES COMPILE_OPTIONS "${HOST_OPT}")
set_source_files_properties(src/native.c src/d3d.c PROPERTIES COMPILE_DEFINITIONS RECOMP_ONE_BLOCK)
# The same for the port's own busy code, with GCC and counts taken on the console (src/vita_gcov.c). GCOV=generate: the build that
# counts (branches only: the toolchain has no value counters). GCOV=use: with the counts in pgo/gcda, one <file>.gcda each; those that are not there compile as usual
set(GCOV "use" CACHE STRING "")
set(GCOV_FILES ${XR}/src/kernel/nv2a_pb_exec.c ${XR}/src/kernel/nv2a_glq.c ${XR}/src/kernel/nv2a_vsh_interp.c src/vita_gpu.c src/native.c src/d3d.c)
foreach(f ${GCOV_FILES})
	get_filename_component(name ${f} NAME)
	set(counts ${CMAKE_CURRENT_SOURCE_DIR}/pgo/gcda/${name}.gcda)
	if(GCOV STREQUAL "generate")
		set_property(SOURCE ${f} APPEND PROPERTY COMPILE_OPTIONS -fprofile-arcs -fno-profile-values -fprofile-info-section=gcov_info)
	elseif(GCOV STREQUAL "use" AND PGO AND EXISTS ${counts})
		# GCC takes -fprofile-use as a folder, and looks there for the object's whole path with # for each /
		file(RELATIVE_PATH object ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/${f})
		if(IS_ABSOLUTE ${f})
			file(RELATIVE_PATH object ${CMAKE_CURRENT_SOURCE_DIR} ${f})
		endif()
		string(REPLACE "/" "#" object "${CMAKE_BINARY_DIR}/CMakeFiles/fifastreet.dir/${object}.gcda")
		# and it knows the static functions by the path of their file. pgo/gcda/FOLDER: the one written in the counts, when it is not this
		if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/pgo/gcda/FOLDER)
			file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/pgo/gcda/FOLDER folder)
			file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/gcda)
			execute_process(COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tools/gcda_path.py ${counts} ${CMAKE_BINARY_DIR}/gcda/${object}
				${folder} ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR} RESULT_VARIABLE failed)
			if(failed)
				message(FATAL_ERROR "The counts of ${name} could not be moved to this folder")
			endif()
		else()
			configure_file(${counts} ${CMAKE_BINARY_DIR}/gcda/${object} COPYONLY)
		endif()
		set_property(SOURCE ${f} APPEND PROPERTY COMPILE_OPTIONS -fprofile-use=${CMAKE_BINARY_DIR}/gcda -fprofile-correction -fprofile-partial-training -Wno-coverage-mismatch)
		set_property(SOURCE ${f} APPEND PROPERTY OBJECT_DEPENDS ${counts})
	endif()
endforeach()
if(GCOV STREQUAL "generate")
	set_source_files_properties(src/vita_gcov.c PROPERTIES COMPILE_DEFINITIONS FIFS_GCOV_GENERATE)
	target_link_libraries(fifastreet gcov)
endif()
# -DPROFILE=ON: every translated function says it is running (DAH2_PROF_SECS)
option(PROFILE "" OFF)
if(NOT PROFILE)
	add_compile_definitions(RECOMP_NO_PROF_HOOKS)
	target_compile_definitions(fifastreet PRIVATE RECOMP_NO_PROF_HOOKS)
endif()
target_include_directories(fifastreet PRIVATE ${INCLUDES} ${GEN_DIR})
target_link_libraries(fifastreet
	-Wl,--wrap=sceKernelCreateThread -Wl,--wrap=pte_cancellable_wait -Wl,--wrap=pte_osSemaphorePost
	-Wl,--wrap=clock_gettime -Wl,--wrap=gettimeofday
	-Wl,--wrap=_write_r -Wl,--wrap=_exit -Wl,--wrap=abort -Wl,--wrap=fprintf -Wl,--wrap=vfprintf -Wl,--wrap=printf -Wl,--wrap=vprintf -Wl,--wrap=fputs -Wl,--wrap=puts -Wl,--wrap=fwrite -Wl,--wrap=fputc -Wl,--wrap=putchar
	-Wl,--start-group
	${VITAGL_LIB} vitashark SceShaccCg_stub SceShaccCgExt taihen_stub mathneon SceGxm_stub SceCommonDialog_stub SceIme_stub
	SceDisplay_stub SceAudio_stub SceAvPlayer_stub SceCtrl_stub SceTouch_stub ScePower_stub SceAppMgr_stub
	SceAppUtil_stub SceSysmodule_stub SceKernelDmacMgr_stub SceRtc_stub ScePerf_stub_weak
	stdc++ pthread m c
	-Wl,--end-group)
vita_create_self(eboot.bin fifastreet UNSAFE)
# The bubble and the LiveArea (tools/livearea.py makes them from the user's own disc)
set(ART ${CMAKE_CURRENT_SOURCE_DIR}/../profile/vita)
vita_create_vpk(fifastreet.vpk ${VITA_TITLEID} eboot.bin VERSION ${VITA_VERSION} NAME ${VITA_APP_NAME}
	FILE ${ART}/icon0.png sce_sys/icon0.png
	FILE ${ART}/bg.png sce_sys/livearea/contents/bg.png
	FILE ${ART}/buttons.pak buttons.pak
	FILE ${ART}/startup.png sce_sys/livearea/contents/startup.png
	FILE ${ART}/template.xml sce_sys/livearea/contents/template.xml)
