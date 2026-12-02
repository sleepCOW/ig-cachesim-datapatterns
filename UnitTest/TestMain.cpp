// Builds googletest in this one translation unit and runs all tests.
#include "gtest/gtest.h"
#include "gtest-all.cc"

int main(int argc, char* argv[])
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
