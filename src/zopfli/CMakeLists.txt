cmake_minimum_required(VERSION 3.10 FATAL_ERROR)
project(zopfli LANGUAGES CXX)

add_library(zopfli
	blocksplitter.cpp
	deflate.cpp
	huffman.cpp
	lz77.cpp
	matchfinder.cpp
	refine.cpp
	squeeze.cpp
	tree.cpp
	treesearch.cpp
	util.cpp

	blocksplitter.h
	deflate.h
	hashchain.h
	huffman.h
	lz77.h
	match.h
	matchfinder.h
	refine.h
	squeeze.h
	tree.h
	treesearch.h
	util.h
	zopfli.h)

add_library(zopfli::zopfli ALIAS zopfli)

target_compile_features(zopfli
	PRIVATE
		cxx_std_17)

if(NOT ECT_MULTITHREADING)
	target_compile_definitions(zopfli
		PRIVATE
			NOMULTI=1)
endif()
