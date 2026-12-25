cmake_minimum_required(VERSION 3.10 FATAL_ERROR)
project(png LANGUAGES CXX)

add_library(png
	animation.cpp
	color.cpp
	deflatesize.cpp
	encode.cpp
	filter.cpp
	hidden.cpp
	metadata.cpp
	modesearch.cpp
	optimize.cpp
	orientation.cpp
	paletteorder.cpp
	png.cpp

	animation.h
	color.h
	deflatesize.h
	encode.h
	filter.h
	hidden.h
	imagescore.h
	metadata.h
	modesearch.h
	optimize.h
	orientation.h
	paletteorder.h
	png.h)

add_library(png::png ALIAS png)

target_compile_features(png
	PRIVATE
		cxx_std_17)

if(NOT ECT_MULTITHREADING)
	target_compile_definitions(png
		PRIVATE
			NOMULTI=1)
else()
	find_package(Threads REQUIRED)
	target_link_libraries(png PRIVATE Threads::Threads)
endif()
