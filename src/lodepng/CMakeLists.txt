cmake_minimum_required(VERSION 3.10 FATAL_ERROR)
project(lodepng LANGUAGES CXX)

add_library(lodepng
	lodepng.cpp
	lodepng_util.cpp

	lodepng.h
	lodepng_util.h)

add_library(lodepng::lodepng ALIAS lodepng)

# The genetic filter finder scores candidates on a thread pool, so it follows
# the same ECT_MULTITHREADING switch as the main target.
if(NOT ECT_MULTITHREADING)
	target_compile_definitions(lodepng PRIVATE NOMULTI=1)
else()
	find_package(Threads REQUIRED)
	target_link_libraries(lodepng PRIVATE Threads::Threads)
endif()
