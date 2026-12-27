
#include <catch2/catch_test_macros.hpp>
#include <system_error.hpp>

TEST_CASE("error_code comparisons", "[error_code]") {
    kstd::error_code ec1(7, kstd::generic_category());
    kstd::error_code ec2(7, kstd::generic_category());
    kstd::error_condition cond(7, kstd::generic_category());

    REQUIRE(ec1 == ec2);
    REQUIRE(ec1 == cond);
    REQUIRE(cond == ec1);
}
