# Host test for lib/Fb2 (not wired into test/CMakeLists.txt yet: that file is outside this task).
#
# To run it, add this line to test/CMakeLists.txt:
#   add_subdirectory(${REPO_ROOT}/lib/Fb2/test fb2)
# and set the samples folder (default: the handover results folder on the Windows PC):
#   cmake -S test -B build/test -DFB2_SAMPLES_DIR=C:/dev/salia/pnc/claude/handover-windows/results/fb2-samples
#
# Needs system expat (find_package(EXPAT)); the firmware uses lib/expat. HalStorage, Print, Logging, ZipFile, Utf8 and
# Epub/htmlEntities.h are replaced by the stubs in ./stubs. .fb2.zip is NOT covered on the host (ZipFile stub).

if(NOT FB2_SAMPLES_DIR)
  set(FB2_SAMPLES_DIR "C:/dev/salia/pnc/claude/handover-windows/results/fb2-samples")
endif()

find_package(EXPAT REQUIRED)

add_executable(Fb2Test
  Fb2Test.cpp
  ${REPO_ROOT}/lib/Fb2/src/Fb2Book.cpp
  ${REPO_ROOT}/lib/Fb2/src/Fb2Parser.cpp
  ${REPO_ROOT}/lib/Fb2/src/Fb2Encoding.cpp
  ${REPO_ROOT}/lib/Fb2/src/Fb2Types.cpp
  ${REPO_ROOT}/lib/Fb2/src/Fb2ToHtml.cpp
)
target_include_directories(Fb2Test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs
  ${REPO_ROOT}/lib/Fb2/include
  ${REPO_ROOT}/lib/XmlParserUtils
)
target_compile_definitions(Fb2Test PRIVATE FB2_SAMPLES_DIR="${FB2_SAMPLES_DIR}")
target_link_libraries(Fb2Test PRIVATE crosspoint_test_common EXPAT::EXPAT GTest::gtest_main)
gtest_discover_tests(Fb2Test)
