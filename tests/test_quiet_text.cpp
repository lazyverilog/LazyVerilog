#include "quiet_text.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>

TEST_CASE("quiet text: where a comment or a string ends", "[quiet-text]") {
    const auto quiet = [](const std::string& text) {
        return text.substr(0, past_quiet(text, 0));
    };
    CHECK(quiet("// a \" b\nc") == "// a \" b");
    CHECK(quiet("/* \" // */ c") == "/* \" // */");
    CHECK(quiet("/*/ c */ d") == "/*/ c */");
    CHECK(quiet("/* open") == "/* open");
    CHECK(quiet("/ 2").empty());
    CHECK(quiet("a").empty());

    CHECK(quiet("\"a // \\\" b\" c") == "\"a // \\\" b\"");
    CHECK(quiet("\"\" c") == "\"\"");
    // Not closed: it ends with its line, unless that is carried on.
    CHECK(quiet("\"a\nb\"") == "\"a\n");
    CHECK(quiet("\"a\\\nb\" c") == "\"a\\\nb\"");
    CHECK(quiet("\"a\\\r\nb\" c") == "\"a\\\r\nb\"");
    CHECK(quiet("\"a\\") == "\"a\\");

    CHECK(quiet("\"\"\"a\" b,\n\"c\"\"\" d") == "\"\"\"a\" b,\n\"c\"\"\"");
    CHECK(quiet("\"\"\"a\\\"\"\"\" d") == "\"\"\"a\\\"\"\"\"");
    CHECK(quiet("\"\"\"a") == "\"\"\"a");
}

TEST_CASE("quiet text: a string of a define's body ends at its own quote", "[quiet-text]") {
    const auto past = [](const std::string& text) {
        return text.substr(0, past_macro_string(text, 0));
    };
    CHECK(past("`\"a, \" // b`\" c") == "`\"a, \" // b`\"");
    CHECK(past("`\"a `\\`\"b`\\`\" c`\" d") == "`\"a `\\`\"b`\\`\" c`\"");
    CHECK(past("`\"a\\\nb`\" c") == "`\"a\\\nb`\"");
    CHECK(past("`\"a\nb`\" c") == "`\"a");
    CHECK(past("`A").empty());
}

TEST_CASE("quiet text: only the code is left, where it was", "[quiet-text]") {
    CHECK(only_code("f(\"a,b\", /* ( */ 2) // )\n;") == "f(     ,         2)     \n;");
    CHECK(only_code("a /* b\nc */ d") == "a     \n     d");
    CHECK(only_code("\"\"\"a\" (,\n\"\"\" b") == "        \n    b");
    CHECK(only_code("`\"(,`\" b") == "       b");
    // The quote of an escaped name opens no string.
    CHECK(only_code("\\\"a (b)") == "\\\"a (b)");
}
