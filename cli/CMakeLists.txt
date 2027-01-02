# adr: Advanced Dirt Removal on the command line (no OFX host needed).
# The engine is linked in statically, so the program is self-contained.
find_package(ZLIB QUIET)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_executable(adr src/main.cpp src/image_io.cpp src/exr_piz.cpp)
target_link_libraries(adr PRIVATE adr_engine_static)
target_include_directories(adr PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(adr PRIVATE
  ADR_CLI_VERSION="${PROJECT_VERSION}"
  ADR_CLI_DEFAULT_MODEL="${CMAKE_CURRENT_SOURCE_DIR}/../ofx/resources/recovery-model.bin")
if(ZLIB_FOUND)
  target_link_libraries(adr PRIVATE ZLIB::ZLIB)
  target_compile_definitions(adr PRIVATE ADR_CLI_HAVE_ZLIB=1)
else()
  message(STATUS "adr: zlib not found; ZIP-compressed OpenEXR is not available")
  target_compile_definitions(adr PRIVATE ADR_CLI_HAVE_ZLIB=0)
endif()
if(MSVC)
  target_compile_options(adr PRIVATE /W4 /EHsc)
else()
  target_compile_options(adr PRIVATE -Wall -Wextra -Wno-misleading-indentation -ffp-contract=off)
endif()
# The auto-recovery model travels with the program (weights under WEIGHTS_LICENSE).
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/../ofx/resources/recovery-model.bin
  ${CMAKE_CURRENT_BINARY_DIR}/recovery-model.bin COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/../WEIGHTS_LICENSE
  ${CMAKE_CURRENT_BINARY_DIR}/WEIGHTS_LICENSE.txt COPYONLY)
# So is the dirt detection model, when the build packs one (Dirt check, Find dirt).
if(ADR_FIGUE_MODEL_FILE)
  configure_file("${ADR_FIGUE_MODEL_FILE}" ${CMAKE_CURRENT_BINARY_DIR}/figue-model.bin COPYONLY)
endif()

# Called through a link on the PATH, the program must still find its model.
if(UNIX)
  add_test(NAME adr_cli_on_path COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/on_path.sh $<TARGET_FILE:adr>)
endif()

# The agent interface (adr controls, adr guide), checked against the plugin's own parameter
# definitions, and the options that are not plain controls. CPU backend, synthetic frames.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  add_test(NAME adr_cli_agent_interface COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_agent_interface.py $<TARGET_FILE:adr>)
endif()

# The parity host uses dlopen; it is built on macOS and Linux.
if(WIN32)
  set(_adr_cli_tests_default OFF)
else()
  set(_adr_cli_tests_default ON)
endif()
option(ADR_BUILD_CLI_TESTS "Build the CLI parity host (loads the built plugin binary)" ${_adr_cli_tests_default})
if(ADR_BUILD_CLI_TESTS)
  # Minimal OFX host that dlopens the plugin and hashes what it renders.
  add_executable(adr_plugin_parity tests/plugin_parity_host.cpp src/image_io.cpp src/exr_piz.cpp)
  target_include_directories(adr_plugin_parity PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../ofx/vendor/openfx/include)
  target_link_libraries(adr_plugin_parity PRIVATE ${CMAKE_DL_LIBS})
  if(ZLIB_FOUND)
    target_link_libraries(adr_plugin_parity PRIVATE ZLIB::ZLIB)
    target_compile_definitions(adr_plugin_parity PRIVATE ADR_CLI_HAVE_ZLIB=1)
  else()
    target_compile_definitions(adr_plugin_parity PRIVATE ADR_CLI_HAVE_ZLIB=0)
  endif()
endif()
