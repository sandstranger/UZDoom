make_release_only()

if (MSVC)
	set( CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /wd4244" )
endif()

add_library( miniz miniz.c )
target_compile_definitions( miniz PRIVATE -DMINIZ_NO_STDIO )
target_include_directories( miniz INTERFACE "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>" )
if( ANDROID )
	# The zlib API the engine calls through miniz.h (inflate and deflate of archives and PNGs, crc32, compress2,
	# uncompress) is the app's zlib-ng (ZLIB::ZLIB: NEON / ARMv8 CRC32), not miniz's: miniz.h includes its zlib.h
	# and leaves its own zlib-compatible names out. miniz keeps its mz_* API (the zip writer of the error window).
	target_compile_definitions( miniz PUBLIC UZD_ZLIB_NG MINIZ_NO_ZLIB_COMPATIBLE_NAMES )
	target_link_libraries( miniz PUBLIC ZLIB::ZLIB )
endif()