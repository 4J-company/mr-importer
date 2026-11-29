file(
  DOWNLOAD
  https://github.com/cpm-cmake/CPM.cmake/releases/download/v0.40.2/CPM.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/cmake/CPM.cmake
  EXPECTED_HASH SHA256=c8cdc32c03816538ce22781ed72964dc864b2a34a310d3b7104812a5ca2d835d
)
include(${CMAKE_CURRENT_BINARY_DIR}/cmake/CPM.cmake)

# public dependencies
find_package(glm REQUIRED)
find_package(mr-math REQUIRED)
find_package(mr-utils REQUIRED)
find_package(Vulkan REQUIRED)
set(MR_IMPORTER_PUBLIC_DEPS
  glm::glm
  mr-math::mr-math
  mr-utils::mr-utils
  Vulkan::Headers
)

# private dependencies
find_package(meshoptimizer REQUIRED)
find_package(fastgltf REQUIRED)
find_package(slang REQUIRED)
find_package(TBB REQUIRED)
find_package(Ktx REQUIRED)
find_package(Tracy REQUIRED)
find_package(draco REQUIRED)

# LightUSD v1.0.0's default product is "next". That product returns before the
# legacy build and exports lightusd::next (real target lightusd_next), not
# lightusd::lightusd_static. Alias the historical name onto the next library.
CPMAddPackage(
  NAME LightUSD
  GITHUB_REPOSITORY lighttransport/LightUSD
  GIT_TAG v1.0.0
  GIT_SHALLOW ON
  OPTIONS
    "LIGHTUSD_BUILD_TESTS OFF"
    "LIGHTUSD_BUILD_EXAMPLES OFF"
    "LIGHTUSD_NEXT_BUILD_EXAMPLES OFF"
    "LIGHTUSD_NEXT_BUILD_TESTS OFF"
    "LIGHTUSD_NEXT_BUILD_TOOLS OFF"
    "LIGHTUSD_NEXT_BUILD_SHARED_C_API OFF"
    "LIGHTUSD_BUILD_TOOLS OFF"
    "LIGHTUSD_WITH_TYDRA OFF"
    "LIGHTUSD_WITH_USDOBJ OFF"
)
if(NOT TARGET lightusd::next)
  message(FATAL_ERROR "LightUSD v1.0.0 did not export lightusd::next")
endif()
if(NOT TARGET lightusd::lightusd_static)
  add_library(lightusd::lightusd_static ALIAS lightusd_next)
endif()
# The shared C API is the only upstream place that marks these static
# libraries PIC. A shared importer still links them, so set it here.
# Archives also have to sit next to libmr-importer-lib.a. Conan editable
# packages and cmake_layout search that directory, and LightUSD writes its
# own output under _deps.
if(TARGET lightusd_next AND TARGET lightusd_core_c)
  set_target_properties(lightusd_next lightusd_core_c PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()

CPMAddPackage("gh:spnda/dds_image#main")
if(TARGET dds_image)
  # The fetched tree lives under the build directory. Export it with a
  # build/install split so install(TARGETS) does not publish that path.
  set_property(TARGET dds_image PROPERTY INTERFACE_INCLUDE_DIRECTORIES
    "$<BUILD_INTERFACE:${dds_image_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>")
endif()
CPMAddPackage(
  NAME wuffs
  GITHUB_REPOSITORY google/wuffs-mirror-release-c
  GIT_TAG main
  DOWNLOAD_ONLY
)
if (${wuffs_ADDED})
  add_library(wuffs INTERFACE "")
  target_include_directories(wuffs INTERFACE
    $<BUILD_INTERFACE:${wuffs_SOURCE_DIR}/release/c>
    $<INSTALL_INTERFACE:include>)
endif()

set(MR_IMPORTER_PRIVATE_DEPS
  meshoptimizer::meshoptimizer
  fastgltf::fastgltf
  slang::slang
  TBB::tbb
  KTX::ktx
  draco::draco
  lightusd::lightusd_static
  dds_image
  wuffs
  Tracy::TracyClient
)

# Conan exposes boost::boost as every component, including Boost.Test. Those
# static libraries define main, so they would replace GoogleTest in executables.
if(TARGET boost::boost)
  get_target_property(_mr_importer_boost_libs boost::boost INTERFACE_LINK_LIBRARIES)
  list(REMOVE_ITEM _mr_importer_boost_libs
    Boost::unit_test_framework
    Boost::test_exec_monitor
    Boost::prg_exec_monitor)
  set_property(TARGET boost::boost PROPERTY INTERFACE_LINK_LIBRARIES "${_mr_importer_boost_libs}")
  unset(_mr_importer_boost_libs)
endif()
