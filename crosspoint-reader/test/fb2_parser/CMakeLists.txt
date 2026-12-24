# lib/Fb2 against the firmware's own expat (lib/expat), with the host stubs of lib/Fb2/test.
add_executable(Fb2ParserTest
  Fb2ParserTest.cpp
  ${REPO_ROOT}/lib/Fb2/src/Fb2Book.cpp
  ${REPO_ROOT}/lib/Fb2/src/Fb2Parser.cpp
  ${REPO_ROOT}/lib/Fb2/src/Fb2Encoding.cpp
  ${REPO_ROOT}/lib/Fb2/src/Fb2Types.cpp
  ${REPO_ROOT}/lib/expat/xmlparse.c
  ${REPO_ROOT}/lib/expat/xmlrole.c
  ${REPO_ROOT}/lib/expat/xmltok.c
)
target_include_directories(Fb2ParserTest PRIVATE
  ${REPO_ROOT}/lib/Fb2/test/stubs
  ${REPO_ROOT}/lib/Fb2/include
  ${REPO_ROOT}/lib/XmlParserUtils
  ${REPO_ROOT}/lib/expat
)
target_compile_definitions(Fb2ParserTest PRIVATE XML_GE=0 XML_CONTEXT_BYTES=0)
target_link_libraries(Fb2ParserTest PRIVATE crosspoint_test_common GTest::gtest_main)
gtest_discover_tests(Fb2ParserTest)
