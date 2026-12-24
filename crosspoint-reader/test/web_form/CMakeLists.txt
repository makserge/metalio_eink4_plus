add_executable(WebFormTest
  WebFormTest.cpp
  ${REPO_ROOT}/src/activities/browser/WebForm.cpp
)

target_include_directories(WebFormTest PRIVATE
  ${REPO_ROOT}/src/activities/browser
)

target_compile_definitions(WebFormTest PRIVATE WEB_HOST_TEST)

target_link_libraries(WebFormTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(WebFormTest)
