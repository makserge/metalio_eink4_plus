find_package(EXPAT REQUIRED)

add_executable(RssRulesTest
  RssRulesTest.cpp
  ${REPO_ROOT}/lib/Fb2/src/Fb2Encoding.cpp
)

target_include_directories(RssRulesTest PRIVATE
  ${REPO_ROOT}/src/network
  ${REPO_ROOT}/lib/Fb2/src
)

target_link_libraries(RssRulesTest PRIVATE
  crosspoint_test_common
  EXPAT::EXPAT
  GTest::gtest_main
)

gtest_discover_tests(RssRulesTest)
