cmake_minimum_required( VERSION 3.16 )

# Interpreter only. Hardware bound checks stay off: on Windows they install a
# vectored exception handler that would run ahead of the process crash VEH.
set( WAMR_BUILD_PLATFORM "windows" )
set( WAMR_BUILD_TARGET "X86_64" )
set( WAMR_BUILD_INTERP 1 )
set( WAMR_BUILD_FAST_INTERP 1 )
set( WAMR_BUILD_AOT 0 )
set( WAMR_BUILD_JIT 0 )
set( WAMR_BUILD_FAST_JIT 0 )
set( WAMR_BUILD_INSTRUCTION_METERING 1 )
set( WAMR_DISABLE_HW_BOUND_CHECK 1 )
set( WAMR_DISABLE_STACK_HW_BOUND_CHECK 1 )
set( WAMR_BUILD_LIBC_BUILTIN 0 )
set( WAMR_BUILD_LIBC_WASI 0 )
set( WAMR_BUILD_SHARED_MEMORY 0 )
set( WAMR_BUILD_THREAD_MGR 0 )
set( WAMR_BUILD_LIB_PTHREAD 0 )
set( WAMR_BUILD_MULTI_MODULE 0 )
set( WAMR_BUILD_MEMORY64 0 )
set( WAMR_BUILD_SIMD 0 )
set( WAMR_BUILD_DUMP_CALL_STACK 1 )
set( WAMR_BUILD_BULK_MEMORY 1 )
set( WAMR_BUILD_REF_TYPES 1 )

include( ${CMAKE_CURRENT_LIST_DIR}/build-scripts/runtime_lib.cmake )

if( MSVC )
	foreach( flag_var CMAKE_C_FLAGS CMAKE_C_FLAGS_DEBUG CMAKE_C_FLAGS_RELEASE CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE )
		if( "${${flag_var}}" MATCHES "/MD" )
			string( REPLACE "/MD" "/MT" ${flag_var} "${${flag_var}}" )
		endif()
	endforeach()
endif()

add_library( wamr STATIC ${WAMR_RUNTIME_LIB_SOURCE} )

set_target_properties( wamr PROPERTIES
	FOLDER "${FOLDER_CONTEXT}"
	INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF
	INTERPROCEDURAL_OPTIMIZATION_PROFILE OFF
)

target_include_directories( wamr PUBLIC
	${CMAKE_CURRENT_LIST_DIR}/core/iwasm/include
)

if( MSVC )
	target_compile_options( wamr PRIVATE
		$<$<AND:$<COMPILE_LANGUAGE:C>,$<CONFIG:Release>>:/MT>
		$<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/MT>
		$<$<COMPILE_LANGUAGE:C>:/W0>
		$<$<COMPILE_LANGUAGE:CXX>:/W0>
	)
endif()
