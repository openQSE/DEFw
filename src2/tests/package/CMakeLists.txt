# A project outside DEFw that finds an installed libdefw2, as a consumer
# such as qfw-slurm would: by find_package, or, with DEFW2_BY_PKG_CONFIG,
# by pkg_check_modules, as qfw-slurm finds MUNGE.
cmake_minimum_required(VERSION 3.20)
project(defw2_consumer LANGUAGES C)

option(DEFW2_BY_PKG_CONFIG "Find libdefw2 with pkg-config" OFF)

add_executable(defw2_consumer defw2_consumer.c)
if(DEFW2_BY_PKG_CONFIG)
	find_package(PkgConfig REQUIRED)
	pkg_check_modules(DEFW2 REQUIRED IMPORTED_TARGET defw2>=0.1)
	target_link_libraries(defw2_consumer PRIVATE PkgConfig::DEFW2)
else()
	find_package(defw2 0.1 REQUIRED)
	target_link_libraries(defw2_consumer PRIVATE defw2::defw2)
endif()
