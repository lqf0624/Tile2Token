cmake_minimum_required(VERSION 3.16)
if(POLICY CMP0144)
  cmake_policy(SET CMP0144 NEW)
endif()
project(TileSim VERSION 0.0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# An embedding project owns its test policy. Do not add Python checks,
# compatibility fixtures or CTest settings to the parent by default.
set(TILESIM_STANDALONE OFF)
set(TILESIM_DEVELOPER_DEFAULT OFF)
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  set(TILESIM_STANDALONE ON)
  include(CTest)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/TileSimDevelopment.cmake")
    set(TILESIM_DEVELOPER_DEFAULT ON)
  endif()
endif()
option(TILESIM_BUILD_DEVELOPER_COMPONENTS "Build inspection tools, compatibility fixtures and full tests" ${TILESIM_DEVELOPER_DEFAULT})
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(Threads REQUIRED)

# Existing command lines may still pass these. Neither flag selects a backend.
foreach(_legacy_flag IN ITEMS TILESIM_ENABLE_ASTRA_UPSTREAM TILESIM_ENABLE_CHAKRA_IMPORT)
  if(DEFINED ${_legacy_flag})
    message(STATUS "Ignoring obsolete ${_legacy_flag}=${${_legacy_flag}}")
  endif()
endforeach()
if(TILESIM_BUILD_DEVELOPER_COMPONENTS AND NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/TileSimDevelopment.cmake")
  message(FATAL_ERROR "Developer tools require the full TileSim source checkout.")
endif()
if(TILESIM_BUILD_DEVELOPER_COMPONENTS)
  option(TILESIM_ENABLE_LOCAL_DEV_EXECUTOR "Enable developer executor tests" ON)
endif()
option(TILESIM_ENABLE_VERILATOR_CYCLE "Build the pinned S6 Verilator Cycle hotspot backend" OFF)
set(TILESIM_VERILATOR_REQUIRED_VERSION "5.020")
set(TILESIM_VERILATOR_PACKAGE_REVISION "5.020-1")

option(TILESIM_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(TILESIM_ENABLE_CLANG_TIDY "Run clang-tidy during compilation" OFF)

# Compatibility target for older integrations. Warning policy stays local.
add_library(TileSimProjectOptions INTERFACE)
add_library(TileSim::ProjectOptions ALIAS TileSimProjectOptions)
target_compile_features(TileSimProjectOptions INTERFACE cxx_std_17)

if(MSVC)
  add_compile_options(/W4)
  if(TILESIM_WARNINGS_AS_ERRORS)
    add_compile_options(/WX)
  endif()
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
  if(TILESIM_WARNINGS_AS_ERRORS)
    add_compile_options(-Werror)
  endif()
endif()

if(TILESIM_ENABLE_CLANG_TIDY)
  find_program(TILESIM_CLANG_TIDY_EXECUTABLE NAMES clang-tidy REQUIRED)
  set(TILESIM_CLANG_TIDY_COMMAND
      "${TILESIM_CLANG_TIDY_EXECUTABLE};--warnings-as-errors=*")
endif()

set(TILESIM_SOURCES
  src/Core/TileLangKernelProgram.cpp
  src/Core/TileLangModelExecution.cpp
  src/Core/AgentOrchestration.cpp
  src/Core/CandidateExploration.cpp
  src/Core/CanonicalTraceGeneration.cpp
  src/Core/FidelityPolicy.cpp
  src/Core/JsonValue.cpp
  src/Core/LayerAdapters.cpp
  src/Core/LayerCalibration.cpp
  src/Core/LayerExecutionHost.cpp
  src/Core/LayerMetrics.cpp
  src/Core/LayerTraceLoader.cpp
  src/Core/LayerValidation.cpp
  src/Core/MechanismContracts.cpp
  src/Core/PlatformContracts.cpp
  src/Core/PartitionedDesCheckpointArchive.cpp
  src/Core/PartitionedDesKernel.cpp
  src/Core/ExecutionResourceIntentBuilder.cpp
  src/Core/ExecutionPartitionTrace.cpp
  src/Core/ExecutionPartitionProgram.cpp
  src/Core/TraceResourceEvents.cpp
  src/Core/TraceIterationEvents.cpp
  src/Core/KernelEfficiency.cpp
  src/Core/CalibrationProfileJson.cpp
  src/Core/CalibrationProfiles.cpp
  src/Core/KernelMemoryTraffic.cpp
  src/Core/KernelExecution.cpp
  src/Core/UnifiedKernelExpansion.cpp
  src/Core/DenseAttentionExecution.cpp
  src/Core/ParallelExecution.cpp
  src/Core/DenseRankExecution.cpp
  src/Core/DevicePlacementProfiles.cpp
  src/Core/DenseModelExecution.cpp
  src/Core/DeviceCommandProgram.cpp
  src/Core/ResourceBoundaryExecution.cpp
  src/Core/MoeCallBoundary.cpp
  src/Core/MoeDecodeBoundary.cpp
  src/Core/DensePrefillBoundary.cpp
  src/Core/DenseDecodeBoundary.cpp
  src/Core/AdaptiveSharedLink.cpp
  src/Core/DenseGemmExecution.cpp
  src/Core/MoeExpertExecution.cpp
  src/Core/DenseExecutionBudget.cpp
  src/Core/CreditLinkWindowExport.cpp
  src/Core/DenseRuntimeHost.cpp
  src/Core/DenseRuntimeBudget.cpp
  src/Core/DenseRuntimeDevice.cpp
  src/Core/DenseRuntimePreparation.cpp
  src/Core/DenseRuntimeReport.cpp
  src/Core/DenseRuntimeSnapshot.cpp
  src/Core/DenseTailAttribution.cpp
  src/Core/NetworkWaitAttribution.cpp
  src/Core/DeterministicDesKernel.cpp
  src/Core/ResourceConvergence.cpp
  src/Core/RuntimeReplay.cpp
  src/Core/RuntimeCapabilities.cpp
  src/Core/S7ResourceSemantics.cpp
  src/Core/RuntimeBatchLowering.cpp
  src/Core/StableBoundaryDesHost.cpp
  src/Core/S2CollectiveLowering.cpp
  src/Core/S2ResourceLowering.cpp
  src/Core/Sha256.cpp
  src/Core/SimulationTypes.cpp
  src/Core/TextSupport.cpp
  src/Core/TracePackageAdapter.cpp
  src/Core/TracePackageObjects.cpp
  src/Core/TraceKindDetection.cpp
  src/Core/TransitionalPathRegistry.cpp
  src/Core/UnifiedSimulationEventIngress.cpp
  src/Core/Week5Contracts.cpp
  src/Core/WindTunnel.cpp
  src/Core/WindTunnelArtifacts.cpp
  src/Core/WindTunnelDesignSpace.cpp
  src/Core/WindTunnelDesignValidation.cpp
  src/Core/WindTunnelEvidence.cpp
  src/Core/WindTunnelEvidenceBinding.cpp
  src/Core/WindTunnelFidelity.cpp
  src/Core/WindTunnelProvenance.cpp
  src/Core/WindTunnelReportValidation.cpp
  src/S0_Workload/WorkloadConverter.cpp
  src/S0_Workload/WorkloadDescription.cpp
  src/S0_Workload/WorkloadLoader.cpp
  src/S0_Workload/WorkloadModel.cpp
  src/S1_Runtime/EngineSemanticProfile.cpp
  src/S1_Runtime/RuntimePolicy.cpp
  src/S1_Runtime/RuntimeStateMachine.cpp
  src/S2_Execution/ExecutionFragmentBuilder.cpp
  src/S3_Memory/KVMemory.cpp
  src/S3_Memory/KVCacheStateMachine.cpp
  src/S4_Device/DeviceResourceStateMachine.cpp
  src/S4_Device/KernelDeviceSubmission.cpp
  src/S4_Device/DeviceCostModel.cpp
  src/S4_Device/GpuParticipation.cpp
  src/S5_Collective/CollectiveStateMachine.cpp
  src/S5_Collective/CollectiveSemantics.cpp
  src/S6_Fabric/FabricTopology.cpp
  src/S6_Fabric/FlowDesFabricModule.cpp
  src/S6_Fabric/CreditLinkCycleModel.cpp
  src/S6_Fabric/ModularFabric.cpp
  src/S6_Fabric/NativeOnlineFabricModule.cpp
  src/S6_Fabric/SueFabricModule.cpp
  src/S6_Fabric/SueOnline.cpp
  src/S6_Fabric/SueCausalHistory.cpp
  src/S8_Validation/CalibrationWorkflow.cpp
  src/S8_Validation/CalibrationEvidence.cpp
  src/S8_Validation/IndependentValidation.cpp
  src/S8_Validation/HardwareValidationLayer.cpp
  src/S9_Metrics/EvidenceContracts.cpp
)

add_library(TileSimLib ${TILESIM_SOURCES})
add_library(TileSim::TileSim ALIAS TileSimLib)
add_library(TileSim::TileSimLib ALIAS TileSimLib)
target_include_directories(TileSimLib
  PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
# The only public build requirements are the language level and threads.
target_compile_features(TileSimLib PUBLIC cxx_std_17)
target_link_libraries(TileSimLib PUBLIC Threads::Threads)
add_compile_definitions(TILESIM_ENABLE_VERILATOR_CYCLE=$<BOOL:${TILESIM_ENABLE_VERILATOR_CYCLE}>)

if(TILESIM_ENABLE_VERILATOR_CYCLE)
  if(NOT EXISTS "${PROJECT_SOURCE_DIR}/rtl/S6_Fabric/credit_link/tilesim_credit_link.sv")
    message(FATAL_ERROR "The optional Cycle backend requires the RTL from the full TileSim checkout.")
  endif()
  if(NOT UNIX)
    message(FATAL_ERROR "The first Verilator Cycle backend is Linux/WSL only")
  endif()
  find_program(TILESIM_VERILATOR_EXECUTABLE NAMES verilator REQUIRED)
  execute_process(
    COMMAND ${TILESIM_VERILATOR_EXECUTABLE} --version
    OUTPUT_VARIABLE TILESIM_VERILATOR_VERSION_OUTPUT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE TILESIM_VERILATOR_VERSION_RESULT)
  if(NOT TILESIM_VERILATOR_VERSION_RESULT EQUAL 0)
    message(FATAL_ERROR "Verilator version discovery failed closed")
  endif()
  string(REGEX MATCH "^Verilator ([0-9]+\\.[0-9]+)" _verilator_match
               "${TILESIM_VERILATOR_VERSION_OUTPUT}")
  if(NOT CMAKE_MATCH_1 STREQUAL TILESIM_VERILATOR_REQUIRED_VERSION)
    message(FATAL_ERROR
      "Verilator version mismatch: required ${TILESIM_VERILATOR_REQUIRED_VERSION}, got '${TILESIM_VERILATOR_VERSION_OUTPUT}'")
  endif()
  if(NOT TILESIM_VERILATOR_VERSION_OUTPUT MATCHES "\\(Debian ${TILESIM_VERILATOR_PACKAGE_REVISION}\\)")
    message(FATAL_ERROR
      "Verilator package revision mismatch: required ${TILESIM_VERILATOR_PACKAGE_REVISION}, got '${TILESIM_VERILATOR_VERSION_OUTPUT}'")
  endif()
  find_package(verilator ${TILESIM_VERILATOR_REQUIRED_VERSION} EXACT REQUIRED)
  set(TILESIM_CREDIT_LINK_RTL_SOURCE
      "${PROJECT_SOURCE_DIR}/rtl/S6_Fabric/credit_link/tilesim_credit_link.sv")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${TILESIM_CREDIT_LINK_RTL_SOURCE}")
  file(SHA256
    "${TILESIM_CREDIT_LINK_RTL_SOURCE}"
    TILESIM_CREDIT_LINK_RTL_SHA256)
  set(TILESIM_CREDIT_LINK_BUILD_MANIFEST
      "verilator=${TILESIM_VERILATOR_PACKAGE_REVISION};top=tilesim_credit_link;trace=vcd;assert=on;rtl=${TILESIM_CREDIT_LINK_RTL_SHA256}")
  string(SHA256 TILESIM_CREDIT_LINK_BUILD_MANIFEST_SHA256
         "${TILESIM_CREDIT_LINK_BUILD_MANIFEST}")
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/tilesim_credit_link_build_manifest.txt"
       "${TILESIM_CREDIT_LINK_BUILD_MANIFEST}\nmanifest_sha256=${TILESIM_CREDIT_LINK_BUILD_MANIFEST_SHA256}\n")

  add_library(TileSimVerilatorCreditLinkBackend STATIC
    src/S6_Fabric/VerilatorCreditLinkBackend.cpp)
  target_include_directories(TileSimVerilatorCreditLinkBackend
    PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>)
  target_link_libraries(TileSimVerilatorCreditLinkBackend
    PUBLIC TileSimLib PRIVATE TileSim::ProjectOptions)
  target_compile_definitions(TileSimVerilatorCreditLinkBackend PRIVATE
    TILESIM_VERILATOR_PACKAGE_REVISION="${TILESIM_VERILATOR_PACKAGE_REVISION}"
    TILESIM_CREDIT_LINK_RTL_SHA256="${TILESIM_CREDIT_LINK_RTL_SHA256}"
    TILESIM_CREDIT_LINK_BUILD_MANIFEST_SHA256="${TILESIM_CREDIT_LINK_BUILD_MANIFEST_SHA256}")
  target_compile_definitions(TileSimLib PRIVATE
    TILESIM_VERILATOR_PACKAGE_REVISION="${TILESIM_VERILATOR_PACKAGE_REVISION}")
  verilate(TileSimVerilatorCreditLinkBackend
    SOURCES "${TILESIM_CREDIT_LINK_RTL_SOURCE}"
    TOP_MODULE tilesim_credit_link
    TRACE
    OPT_SLOW -Wno-error
    OPT_FAST -Wno-error
    OPT_GLOBAL -Wno-error
    VERILATOR_ARGS --assert --Wall -Wno-fatal)
endif()

if(TILESIM_ENABLE_CLANG_TIDY)
  set_property(TARGET TileSimLib PROPERTY CXX_CLANG_TIDY "${TILESIM_CLANG_TIDY_COMMAND}")
endif()

# Dense archive data-layout and transition fingerprint. A different build is rejected,
# rather than decoding positional fields with changed meaning.
file(GLOB_RECURSE TILESIM_DENSE_ARCHIVE_HEADERS CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h")
set(TILESIM_DENSE_ARCHIVE_INPUTS ${TILESIM_DENSE_ARCHIVE_HEADERS}
  "${CMAKE_CURRENT_SOURCE_DIR}/src/Core/DenseRuntimeHost.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/Core/S7ResourceSemantics.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/S1_Runtime/RuntimeStateMachine.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/S3_Memory/KVCacheStateMachine.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/S4_Device/DeviceResourceStateMachine.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/S5_Collective/CollectiveStateMachine.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/S6_Fabric/FlowDesFabricModule.cpp")
foreach(TILESIM_DENSE_ARCHIVE_SOURCE IN LISTS TILESIM_SOURCES)
  if(IS_ABSOLUTE "${TILESIM_DENSE_ARCHIVE_SOURCE}")
    list(APPEND TILESIM_DENSE_ARCHIVE_INPUTS "${TILESIM_DENSE_ARCHIVE_SOURCE}")
  else()
    list(APPEND TILESIM_DENSE_ARCHIVE_INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/${TILESIM_DENSE_ARCHIVE_SOURCE}")
  endif()
endforeach()
list(REMOVE_DUPLICATES TILESIM_DENSE_ARCHIVE_INPUTS)
set(TILESIM_DENSE_ARCHIVE_LAYOUT "")
foreach(TILESIM_DENSE_ARCHIVE_INPUT IN LISTS TILESIM_DENSE_ARCHIVE_INPUTS)
  file(SHA256 "${TILESIM_DENSE_ARCHIVE_INPUT}" TILESIM_DENSE_ARCHIVE_DIGEST)
  string(APPEND TILESIM_DENSE_ARCHIVE_LAYOUT "${TILESIM_DENSE_ARCHIVE_DIGEST}")
endforeach()
string(APPEND TILESIM_DENSE_ARCHIVE_LAYOUT
  "|${CMAKE_CXX_COMPILER_ID}|${CMAKE_CXX_COMPILER_VERSION}|${CMAKE_BUILD_TYPE}|${CMAKE_CXX_FLAGS}|${CMAKE_CXX_FLAGS_RELEASE}|${CMAKE_CXX_FLAGS_DEBUG}|${TILESIM_ENABLE_VERILATOR_CYCLE}|${TILESIM_BUILD_DEVELOPER_COMPONENTS}")
string(SHA256 TILESIM_DENSE_ARCHIVE_LAYOUT "${TILESIM_DENSE_ARCHIVE_LAYOUT}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${TILESIM_DENSE_ARCHIVE_INPUTS})
configure_file(cmake/DenseArchiveBuildVersion.h.in
  ${CMAKE_CURRENT_BINARY_DIR}/dense-archive-generated/DenseArchiveBuildVersion.h @ONLY)
target_include_directories(TileSimLib PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/dense-archive-generated)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_sources(TileSimLib PRIVATE src/S6_Fabric/SueSystemCFabricModule.cpp)
  set_property(SOURCE src/S6_Fabric/ModularFabric.cpp APPEND PROPERTY COMPILE_DEFINITIONS TILESIM_SUE_SYSTEMC_ADAPTER=1)
endif()
add_executable(TileSimCLI src/apps/TileSimCLI.cpp)
target_compile_definitions(TileSimCLI PRIVATE TILESIM_RELEASE_VERSION="${PROJECT_VERSION}")
target_link_libraries(TileSimCLI PRIVATE TileSim::TileSim)
if(TILESIM_ENABLE_VERILATOR_CYCLE)
  target_link_libraries(TileSimCLI PRIVATE TileSimVerilatorCreditLinkBackend)
endif()
if(TILESIM_ENABLE_CLANG_TIDY)
  set_property(TARGET TileSimCLI PROPERTY CXX_CLANG_TIDY "${TILESIM_CLANG_TIDY_COMMAND}")
endif()



install(
  TARGETS TileSimLib TileSimProjectOptions TileSimCLI
  EXPORT TileSimTargets
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} FILES_MATCHING PATTERN "*.h")
install(
  EXPORT TileSimTargets
  FILE TileSimTargets.cmake
  NAMESPACE TileSim::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/TileSim
)

configure_package_config_file(
  cmake/TileSimConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/TileSimConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/TileSim
)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/TileSimConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion
)
install(
  FILES
    ${CMAKE_CURRENT_BINARY_DIR}/TileSimConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/TileSimConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/TileSim
)

if(TILESIM_BUILD_DEVELOPER_COMPONENTS)
  include(cmake/TileSimDevelopment.cmake)
elseif(TILESIM_STANDALONE AND BUILD_TESTING)
  find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
  add_test(NAME TileSimCpuExamplesTest
    COMMAND ${Python3_EXECUTABLE} -B -S ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_cpu_examples.py
      --cli $<TARGET_FILE:TileSimCLI>)
endif()
