cmake_minimum_required(VERSION 3.22)

if(${CMAKE_VERSION} VERSION_GREATER_EQUAL "3.27.0")
    cmake_policy(SET CMP0144 NEW)    # Remove once we set min cmake version accordingly
endif()
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

project("SNE-Analyses" C CXX)
# Shared generic utilities for ManiVault PointData streaming.
if(NOT TARGET ManiVaultStudio::StreamedPointData)
    include(FetchContent)
    FetchContent_Declare(ManiVaultStudioStreamedPointData
        GIT_REPOSITORY https://github.com/sbvis/manivault-studio-streamed-point-data.git
        GIT_TAG 36ef1261dbc72d85d1f4525026c23f5a49ef0bbe
    )
    FetchContent_MakeAvailable(ManiVaultStudioStreamedPointData)
endif()

# -----------------------------------------------------------------------------
# User options
# -----------------------------------------------------------------------------
option(MV_SNE_USE_ARTIFACTORY_LIBS "Use the prebuilt libraries from artifactory" ON)
option(MV_SNE_USE_AVX "Enable AVX support" OFF)
option(MV_UNITY_BUILD "Combine target source files into batches for faster compilation" OFF)
set(MV_SNE_OPTIMIZATION_LEVEL "2" CACHE STRING "Optimization level for all targets in release builds, e.g. 0, 1, 2")

# -----------------------------------------------------------------------------
# CMake options
# -----------------------------------------------------------------------------
set(VERBOSE TRUE)
set(CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
set(CMAKE_INCLUDE_CURRENT_DIR ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# macros for linking both prebuilt artifactory libraries and locally built ones
include(CMakeLinkUtilities)

# set optimization in release mode
include(CMakeSetOptimizationLevel)

if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /DWIN32 /EHsc /MP /permissive- /Zc:__cplusplus")
    set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} /MDd")
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO} /MD")
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /MD")
endif()

# -----------------------------------------------------------------------------
# Install dependency libraries
# -----------------------------------------------------------------------------

# HDILib, flann and lz4 are available prebuilt in the lkeb-artifactory
if (MV_SNE_USE_ARTIFACTORY_LIBS) 
    set(LIBRARY_INSTALL_DIR ${PROJECT_BINARY_DIR})
    
    if(NOT MV_SNE_ARTIFACTORY_LIBS_INSTALLED)
        message(STATUS "Installing artifactory packages to: ${LIBRARY_INSTALL_DIR}")

        set(HDILib_VERSION 2.0.2)
        set(flann_VERSION 1.9.2)
        set(lz4_VERSION 1.10.0)

        include(FetchContent)
        FetchContent_Declare(cmakesupport
            GIT_REPOSITORY https://github.com/ManiVaultStudio/github-actions
            GIT_TAG main
            GIT_SHALLOW TRUE
            SOURCE_SUBDIR CMakeSupport
        )
        FetchContent_MakeAvailable(cmakesupport)

        message(STATUS "FetchContent: ${cmakesupport_SOURCE_DIR} ${cmakesupport_BINARY_DIR}")
        include("${cmakesupport_SOURCE_DIR}/CMakeSupport/InstallArtifactoryPackage.cmake")

        install_artifactory_package(HDILib ${HDILib_VERSION} biovault TRUE) 

        # Map v145 to the latest compatible Artifactory compiler version (v143).
        if(MSVC AND MSVC_TOOLSET_VERSION EQUAL 145)
            set(MSVC_145_VERSION 17)
        endif()
        install_artifactory_package(flann ${flann_VERSION} lkeb TRUE)
        install_artifactory_package(lz4 ${lz4_VERSION} lkeb TRUE)
        unset(MSVC_145_VERSION)

    endif()

    set(lz4_ROOT "${LIBRARY_INSTALL_DIR}/lz4/lib/cmake" CACHE PATH "Location of lz4 cmake file")
    set(flann_ROOT "${LIBRARY_INSTALL_DIR}/flann/lib/cmake/" CACHE PATH "Location of flann cmake file")
    set(HDILIB_ROOT "${LIBRARY_INSTALL_DIR}/HDILib/lib/cmake/HDILib" CACHE PATH "Location of HDILib cmake file")
    set(kompute_ROOT "${LIBRARY_INSTALL_DIR}/HDILib/lib/cmake/kompute")
    set(fmt_ROOT "${LIBRARY_INSTALL_DIR}/HDILib/lib/cmake/fmt")

    set(MV_SNE_ARTIFACTORY_LIBS_INSTALLED TRUE CACHE BOOL "Use the prebuilt libraries from artifactory" FORCE)
endif()

# -----------------------------------------------------------------------------
# Dependencies
# -----------------------------------------------------------------------------

find_package(Qt6 COMPONENTS Widgets WebEngineWidgets REQUIRED)

find_package(ManiVault COMPONENTS Core PointData ImageData CONFIG QUIET)

find_package(lz4 CONFIG)
if(NOT ${lz4_FOUND})
    find_package(PkgConfig REQUIRED)

    pkg_check_modules(lz4 REQUIRED IMPORTED_TARGET liblz4)
    set(LZ4_TARGET PkgConfig::lz4)
endif()

if(NOT ${lz4_FOUND})
    message (FATAL_ERROR "lz4 NOT found")
endif()
message (STATUS "Found lz4 version ${lz4_VERSION}")

find_package(flann CONFIG)
if(NOT ${flann_FOUND})
    find_package(PkgConfig REQUIRED)

    pkg_check_modules(flann REQUIRED flann)
    set(FLANN_TARGET flann_cpp)
    set(flann_INCLUDE_DIR "${flann_INCLUDE_DIRS}/flann")
endif()

if(NOT ${flann_FOUND})
    message (FATAL_ERROR "flann NOT found")
endif()
message (STATUS "Found flann version ${flann_VERSION}")

find_package(fmt CONFIG REQUIRED)
set_target_properties(fmt::fmt PROPERTIES 
    MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release
)
find_package(kompute CONFIG REQUIRED)
# Tell CMake to use the Release target for Kompute when we build RelWithDebInfo
set_target_properties(kompute::kompute PROPERTIES 
    MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release
)
set_target_properties(kompute::kp_logger PROPERTIES 
    MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release
)
set_target_properties(kompute::kp_shader PROPERTIES 
    MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release
)

# if this project and the HDILib are build as subproject together, we don't need to look for the library
if(TARGET hdidimensionalityreduction AND TARGET hdiutils AND TARGET hdidata)
    if(NOT HDILib_LINK_LIBS)
        set(HDILib_LINK_LIBS hdidimensionalityreduction hdiutils hdidata)
    endif()
    
    if(NOT HDILib_INCLUDE_DIR AND HDILib_SOURCE_DIR)
        set(HDILib_INCLUDE_DIR ${HDILib_SOURCE_DIR})
    endif()
else()
    if(NOT HDILIB_ROOT)
        message(FATAL_ERROR "Define HDILIB_ROOT")
    endif()

    find_package(HDILib COMPONENTS hdidimensionalityreduction hdiutils hdidata CONFIG REQUIRED PATHS ${HDILIB_ROOT})
endif()

if(NOT ${HDILib_FOUND})
    message (FATAL_ERROR "HDILib NOT found")
endif()
message (STATUS "Found HDILib at ${HDILIB_ROOT} with ${HDILib_LINK_LIBS}")

# The Windows Artifactory static archives use /MT, while ManiVault uses /MD.
# HDILib also requests those archives transitively through LINK_ONLY.
if(MSVC AND MV_SNE_USE_ARTIFACTORY_LIBS AND TARGET HDI::hdidimensionalityreduction
   AND TARGET flann::flann_cpp AND TARGET LZ4::lz4_shared)
    set(FLANN_TARGET flann::flann_cpp)
    set(LZ4_TARGET LZ4::lz4_shared)
    get_target_property(hdi_links HDI::hdidimensionalityreduction INTERFACE_LINK_LIBRARIES)
    list(TRANSFORM hdi_links REPLACE "flann::flann_cpp_s" "flann::flann_cpp")
    list(TRANSFORM hdi_links REPLACE "LZ4::lz4_static" "LZ4::lz4_shared")
    set_property(TARGET HDI::hdidimensionalityreduction PROPERTY INTERFACE_LINK_LIBRARIES "${hdi_links}")

    foreach(component IN ITEMS PLUGIN_HSNE PLUGIN_TSNE)
        install(IMPORTED_RUNTIME_ARTIFACTS flann::flann_cpp LZ4::lz4_shared
            RUNTIME DESTINATION . COMPONENT ${component})
    endforeach()
endif()

find_package(OpenGL REQUIRED)
find_package(OpenMP)

if(OpenMP_CXX_FOUND)
    message(STATUS "Found OpenMP")
endif()

if(UNIX)
    message(STATUS "pThreads for Linux")
    find_package(Threads REQUIRED)
endif(UNIX)

set(THIRDPARTY_INCLUDE_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/"
)

set(THIRD_PARTY_JSON
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/json/nlohmann/json.hpp
)

# Checks whether this is the first CMake run for this project.
# If so, sets the CMake Install Prefix to the ManiVault install directory.
# This if-statement must be placed after the project() command to work.
find_package(Eigen3 CONFIG QUIET)
if(NOT TARGET Eigen3::Eigen)
    set(BUILD_TESTING OFF CACHE BOOL "Enable testing for Eigen" FORCE)
    set(EIGEN_BUILD_TESTING OFF CACHE BOOL "Enable creation of Eigen tests" FORCE)
    set(EIGEN_BUILD_DOC OFF CACHE BOOL "Enable creation of Eigen documentation" FORCE)
    set(EIGEN_BUILD_DEMOS OFF CACHE BOOL "Toggles the building of the Eigen demos" FORCE)

    include(FetchContent)
    FetchContent_Declare(eigen
        URL https://gitlab.com/libeigen/eigen/-/archive/5.0.1.tar.gz
    )
    FetchContent_MakeAvailable(eigen)
endif()
manivault_studio_enable_streamed_point_data_pca()
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX ${MV_INSTALL_DIR} CACHE PATH "..." FORCE)
endif()

# -----------------------------------------------------------------------------
# Project targets
# -----------------------------------------------------------------------------

# Source files shared by both Hsne and Tsne plugins
add_subdirectory(src/Common)
add_subdirectory(src/tSNE)
add_subdirectory(src/HSNE)


target_link_libraries(TsneAnalysisPlugin PRIVATE ManiVaultStudio::StreamedPointData)
target_link_libraries(HsneAnalysisPlugin PRIVATE ManiVaultStudio::StreamedPointData)

target_link_libraries(TsneAnalysisPlugin PRIVATE ManiVaultStudio::StreamedPointDataPCA)
target_link_libraries(HsneAnalysisPlugin PRIVATE ManiVaultStudio::StreamedPointDataPCA)
