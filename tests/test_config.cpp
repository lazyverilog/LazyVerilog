#include "config.hpp"
#include "cli_process.hpp"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

/// A directory holding just this config, for one test.
///
/// `catch_discover_tests` gives every test case its own process, and ctest runs
/// those in parallel, so a fixed path here is one directory shared by however
/// many config tests are running at once -- each overwriting the file the others
/// are about to read.  That is a flake that only appears under `ctest -j`, which
/// is how it survived: it reproduced about one run in four at `-j2` and never
/// serially.
///
/// The process id separates concurrent test binaries and the counter separates
/// cases within one, so no two callers can name the same directory.
static fs::path make_temp_toml(const std::string& content) {
    static int counter = 0;
    auto dir = fs::temp_directory_path() /
               ("lv_test_config_" + std::to_string(cli_process::current_process_id()) + "_" +
                std::to_string(counter++));
    fs::remove_all(dir);
    fs::create_directories(dir);
    auto p = dir / "lazyverilog.toml";
    std::ofstream f(p);
    f << content;
    return dir;
}

TEST_CASE("config: missing file returns defaults", "[config]") {
    auto dir = fs::temp_directory_path() / "lv_no_such_dir_xyz123";
    fs::remove_all(dir);
    Config cfg = load_config(dir);
    CHECK(cfg.design.vcode.empty());
    CHECK(cfg.design.define.empty());
    CHECK(cfg.compilation.background_compilation == false);
    CHECK(cfg.inlay_hint.enable == true);
    CHECK(cfg.inlay_hint.argument_names == true);
    CHECK(cfg.folding.enable == true);
    CHECK(cfg.format.indent_size == 2);
    CHECK(cfg.lint.statement.case_missing_default == false);
    CHECK(cfg.lint.style.trailing_whitespace == false);
    CHECK(cfg.lint.naming.register_pattern.empty());
    CHECK(cfg.autoarg.autoarg_on_save == false);
}

TEST_CASE("config: unknown keys and sections are reported, the rest still applies",
          "[config]") {
    auto dir = make_temp_toml(R"(
indent = 4

[unknown_section]
some_key = "value"

[design]
vcode = "test.f"
unknown_design_key = true

[fromat]
indent_size = 4

[format]
indnet_size = 4

[format.statment]
align = true

[lint.instance]
enable = true
severity = "fatal"
)");
    std::string warning;
    ConfigWarning warning_detail;
    Config cfg;
    REQUIRE_NOTHROW(cfg = load_config(dir, &warning, &warning_detail));
    CHECK(cfg.design.vcode == "test.f");
    CHECK(cfg.lint.instance.enable == true);

    const auto& errs = warning_detail.validation_errors;
    auto has = [&](const std::string& needle) {
        return std::any_of(errs.begin(), errs.end(), [&](const std::string& e) {
            return e.find(needle) != std::string::npos;
        });
    };
    CHECK(has("indent: unknown top-level key, ignored (line 2)"));
    CHECK(has("[unknown_section]: unknown section, ignored"));
    CHECK(has("[design].unknown_design_key: unknown key, ignored"));
    CHECK(has("[fromat]: unknown section, ignored"));
    CHECK(has("[format].indnet_size: unknown key, ignored"));
    CHECK(has("[format.statment]: unknown section, ignored"));
    CHECK(has("[lint.instance].severity: invalid value \"fatal\""));
    CHECK(errs.size() == 7);
    CHECK(warning.find("indnet_size") != std::string::npos);
}

TEST_CASE("config: the repository's own lazyverilog.toml has no unknown keys", "[config]") {
    // Every key it sets is read; a reader added without its key, or a key
    // renamed on one side only, shows up here.
    const auto root = fs::path(LAZYVERILOG_SOURCE_DIR);
    std::string warning;
    ConfigWarning warning_detail;
    (void)load_config(root, &warning, &warning_detail);
    CHECK(warning.empty());
}

TEST_CASE("config: the removed line_length options warn and point at column_limit", "[config]") {
    auto dir = make_temp_toml(R"(
[format.function_call]
line_length = 80

[format.function_declaration]
line_length = 70
)");
    std::string warning;
    ConfigWarning warning_detail;
    Config cfg = load_config(dir, &warning, &warning_detail);
    // Ignored: the global limit keeps its default.
    CHECK(cfg.format.column_limit == 0);
    const auto& errs = warning_detail.validation_errors;
    auto has = [&](const std::string& needle) {
        return std::any_of(errs.begin(), errs.end(), [&](const std::string& e) {
            return e.find(needle) != std::string::npos;
        });
    };
    CHECK(has("[format.function_call].line_length: removed, use [format].column_limit; ignored (line 3)"));
    CHECK(has("[format.function_declaration].line_length: removed, use [format].column_limit; ignored (line 6)"));
    CHECK(errs.size() == 2);
}

TEST_CASE("config: the removed arg_count and break_policy = \"always\" warn", "[config]") {
    // An old config still loads: `arg_count` is a key nobody reads, and
    // "always" is no longer one of break_policy's values.
    auto dir = make_temp_toml(R"(
[format.function_call]
break_policy = "always"
arg_count = 3
layout = "hanging"
)");
    std::string warning;
    ConfigWarning warning_detail;
    Config cfg = load_config(dir, &warning, &warning_detail);
    CHECK(cfg.format.function_call.layout == "hanging");
    const auto& errs = warning_detail.validation_errors;
    auto has = [&](const std::string& needle) {
        return std::any_of(errs.begin(), errs.end(), [&](const std::string& e) {
            return e.find(needle) != std::string::npos;
        });
    };
    CHECK(has("[format.function_call].arg_count: unknown key, ignored (line 4)"));
    CHECK(has("[format.function_call].break_policy: invalid value \"always\" (must be one of: \"auto\" \"never\")"));
    CHECK(errs.size() == 2);
}

TEST_CASE("config: a value outside its list is reported and the default kept", "[config]") {
    auto dir = make_temp_toml(R"(
[format.spacing]
binary_operator_spacing = "zzz"

[format.function_call]
layout = "zzz"
)");
    ConfigWarning warning;
    const Config cfg = load_config(dir, nullptr, &warning);
    const Config defaults;
    CHECK(cfg.format.spacing.binary_operator_spacing ==
          defaults.format.spacing.binary_operator_spacing);
    CHECK(cfg.format.function_call.layout == defaults.format.function_call.layout);
    CHECK(warning.validation_errors.size() == 2);
}

TEST_CASE("config: a pattern that does not compile is reported and the default kept",
          "[config]") {
    auto dir = make_temp_toml(R"(
[lint.naming]
module_pattern = "("

[autoff]
register_pattern = "_q$"
)");
    ConfigWarning warning;
    const Config cfg = load_config(dir, nullptr, &warning);
    CHECK(cfg.lint.naming.module_pattern == Config{}.lint.naming.module_pattern);
    CHECK(cfg.autoff.register_pattern == "_q$");
    REQUIRE(warning.validation_errors.size() == 1);
    CHECK(warning.validation_errors[0].find(
              "[lint.naming].module_pattern: not a valid regular expression: \"(\"") !=
          std::string::npos);
}

TEST_CASE("config: parse all sections correctly", "[config]") {
    auto dir = make_temp_toml(R"(
[design]
vcode = "my.f"
define = ["RTL_SIM", "FAST_MODEL"]

[compilation]
background_compilation = true

[inlay_hint]
enable = false
argument_names = false

[folding]
enable = false

[format]
indent_size = 4
blank_lines_between_items = 2
default_indent_level_inside_outmost_block = 0
tab_align = true
column_limit = 90
format_off_comment_pattern = "// lazyverilog: off"
format_on_comment_pattern = "// lazyverilog: on"

[format.statement]
align = true
align_adaptive = true
lhs_min_width = 8
begin_newline = true
wrap_end_else_clauses = true

[format.port_declaration]
align = true
align_adaptive = true
section1_min_width = 6
section2_min_width = 20

[format.var_declaration]
align = true
align_adaptive = true
section1_min_width = 10

[format.instance]
align = true
port_indent_level = 2
instance_port_name_width = 12
align_adaptive = true
space_inside_paren = true
parameter_layout = "hanging"
instance_parameter_name_width = 14
instance_parameter_between_paren_width = 6

[format.function_call]
break_policy = "never"
layout = "hanging"
space_before_paren = true
space_inside_paren = true

[format.function_declaration]
layout = "hanging"
space_before_paren = true

[format.macros]
object_like_expr = ["RTL_STATUS_WIDTH"]
function_like_expr = ["RTL_MASKED"]
statement_like = ["RTL_CHECK_EQ"]
declaration_like = ["RTL_ALERT_CONNECT"]
control_flow_like = ["RTL_IF_ENABLED"]
statement_terminator_like = ["RTL_SEMI"]
block_begin_like = ["RTL_PIPE_STAGE_BEGIN"]
block_end_like = ["RTL_PIPE_STAGE_END"]
whitespace_sensitive = ["RTL_LITERAL_PASTE"]

[format.spacing]
control_keyword_space = false
space_inside_parens = true
space_inside_dimension_brackets = true
binary_operator_spacing = "none"
dimension_binary_operator_spacing = "both"
semicolon_spacing = "both"
range_colon_spacing = "after"
indexed_part_select_spacing = "before"
procedural_event_control_at_spacing = "both"
space_inside_event_control_parens = true

[format.module]
parameter_layout = "hanging"
non_ansi_port_per_line_enabled = true
non_ansi_port_per_line = 4

[format.enum_declaration]
align = true
align_adaptive = true
enum_name_min_width = 8
enum_value_min_width = 12

[format.modport]
align = true
align_adaptive = true
direction_min_width = 8
signal_min_width = 12

[lint]
enable = false

[lint.statement]
enable = true
severity = "hint"
case_missing_default = true
latch_inference_detection = true
explicit_begin = true
no_raw_always = true
blocking_nonblocking_assignments = true

[lint.function]
enable = true
severity = "error"
functions_automatic = true
function_call_style = "named"
explicit_function_lifetime = true
explicit_task_lifetime = true

[lint.module]
enable = true
severity = "warning"
one_module_per_file = true

[lint.instance]
enable = true
severity = "warning"
module_instantiation_style = "named"
stale_instance_diagnostic = true

[lint.naming]
enable = true
severity = "hint"
interface_pattern = ".*_intf$"
struct_pattern = ".*_t$"
union_pattern = ".*_u$"
enum_pattern = ".*_e$"
parameter_pattern = "^P_"
localparam_pattern = "^LP_"
check_module_filename = true
check_package_filename = true
register_pattern = "^r_"

[lint.style]
trailing_whitespace = true

[rtltree]
show_instance_name = false
show_file = false

[autowire]
group_by_instance = true
sort_by_name = true

[autoarg]
autoarg_on_save = true
)");
    Config cfg = load_config(dir);

    CHECK(cfg.design.vcode == "my.f");
    REQUIRE(cfg.design.define.size() == 2);
    CHECK(cfg.design.define[0] == "RTL_SIM");
    CHECK(cfg.design.define[1] == "FAST_MODEL");

    CHECK(cfg.compilation.background_compilation == true);

    CHECK(cfg.inlay_hint.enable == false);
    CHECK(cfg.inlay_hint.argument_names == false);

    CHECK(cfg.folding.enable == false);

    CHECK(cfg.format.indent_size == 4);
    CHECK(cfg.format.blank_lines_between_items == 2);
    CHECK(cfg.format.default_indent_level_inside_outmost_block == 0);
    CHECK(cfg.format.tab_align == true);
    CHECK(cfg.format.format_off_comment_pattern == "// lazyverilog: off");
    CHECK(cfg.format.format_on_comment_pattern == "// lazyverilog: on");

    CHECK(cfg.format.statement.align == true);
    CHECK(cfg.format.statement.align_adaptive == true);
    CHECK(cfg.format.statement.lhs_min_width == 8);
    CHECK(cfg.format.statement.begin_newline == true);
    CHECK(cfg.format.statement.wrap_end_else_clauses == true);

    CHECK(cfg.format.port_declaration.align == true);
    CHECK(cfg.format.port_declaration.align_adaptive == true);
    CHECK(cfg.format.port_declaration.section1_min_width == 6);
    CHECK(cfg.format.port_declaration.section2_min_width == 20);

    CHECK(cfg.format.var_declaration.align == true);
    CHECK(cfg.format.var_declaration.align_adaptive == true);
    CHECK(cfg.format.var_declaration.section1_min_width == 10);

    CHECK(cfg.format.instance.align == true);
    CHECK(cfg.format.instance.port_indent_level == 2);
    CHECK(cfg.format.instance.instance_port_name_width == 12);
    CHECK(cfg.format.instance.align_adaptive == true);
    CHECK(cfg.format.instance.space_inside_paren == true);
    CHECK(cfg.format.instance.parameter_layout == "hanging");
    CHECK(cfg.format.instance.instance_parameter_name_width == 14);
    CHECK(cfg.format.instance.instance_parameter_between_paren_width == 6);

    CHECK(cfg.format.column_limit == 90);
    CHECK(cfg.format.function_call.break_policy == "never");
    CHECK(cfg.format.function_call.layout == "hanging");
    CHECK(cfg.format.function_call.space_before_paren == true);
    CHECK(cfg.format.function_call.space_inside_paren == true);
    CHECK(cfg.format.function_declaration.layout == "hanging");
    CHECK(cfg.format.function_declaration.space_before_paren == true);
    auto has_macro = [](const std::vector<std::string>& names, const char* name) {
        return std::find(names.begin(), names.end(), name) != names.end();
    };
    CHECK(has_macro(cfg.format.macros.object_like_expr, "RTL_STATUS_WIDTH"));
    CHECK(has_macro(cfg.format.macros.function_like_expr, "RTL_MASKED"));
    CHECK(has_macro(cfg.format.macros.statement_like, "RTL_CHECK_EQ"));
    CHECK(has_macro(cfg.format.macros.declaration_like, "RTL_ALERT_CONNECT"));
    CHECK(has_macro(cfg.format.macros.control_flow_like, "RTL_IF_ENABLED"));
    CHECK(has_macro(cfg.format.macros.statement_terminator_like, "RTL_SEMI"));
    CHECK(has_macro(cfg.format.macros.block_begin_like, "RTL_PIPE_STAGE_BEGIN"));
    CHECK(has_macro(cfg.format.macros.block_end_like, "RTL_PIPE_STAGE_END"));
    CHECK(has_macro(cfg.format.macros.whitespace_sensitive, "RTL_LITERAL_PASTE"));

    CHECK(cfg.format.spacing.control_keyword_space == false);
    CHECK(cfg.format.spacing.space_inside_parens == true);
    CHECK(cfg.format.spacing.space_inside_dimension_brackets == true);
    CHECK(cfg.format.spacing.binary_operator_spacing == "none");
    CHECK(cfg.format.spacing.dimension_binary_operator_spacing == "both");
    CHECK(cfg.format.spacing.semicolon_spacing == "both");
    CHECK(cfg.format.spacing.range_colon_spacing == "after");
    CHECK(cfg.format.spacing.indexed_part_select_spacing == "before");
    CHECK(cfg.format.spacing.procedural_event_control_at_spacing == "both");
    CHECK(cfg.format.spacing.space_inside_event_control_parens == true);

    CHECK(cfg.format.module.non_ansi_port_per_line_enabled == true);
    CHECK(cfg.format.module.non_ansi_port_per_line == 4);
    CHECK(cfg.format.module.parameter_layout == "hanging");
    CHECK(cfg.format.enum_declaration.align == true);
    CHECK(cfg.format.enum_declaration.align_adaptive == true);
    CHECK(cfg.format.enum_declaration.enum_name_min_width == 8);
    CHECK(cfg.format.enum_declaration.enum_value_min_width == 12);
    CHECK(cfg.format.modport.align == true);
    CHECK(cfg.format.modport.align_adaptive == true);
    CHECK(cfg.format.modport.direction_min_width == 8);
    CHECK(cfg.format.modport.signal_min_width == 12);

    CHECK(cfg.lint.enable == false);
    CHECK(cfg.lint.statement.enable == true);
    CHECK(cfg.lint.statement.severity == "hint");
    CHECK(cfg.lint.statement.case_missing_default == true);
    CHECK(cfg.lint.function.enable == true);
    CHECK(cfg.lint.function.severity == "error");
    CHECK(cfg.lint.function.functions_automatic == true);
    CHECK(cfg.lint.function.explicit_function_lifetime == true);
    CHECK(cfg.lint.function.explicit_task_lifetime == true);
    CHECK(cfg.lint.function.function_call_style == "named");
    CHECK(cfg.lint.module.enable == true);
    CHECK(cfg.lint.module.one_module_per_file == true);
    CHECK(cfg.lint.instance.module_instantiation_style == "named");
    CHECK(cfg.lint.instance.stale_instance_diagnostic == true);
    CHECK(cfg.lint.statement.latch_inference_detection == true);
    CHECK(cfg.lint.statement.explicit_begin == true);
    CHECK(cfg.lint.statement.no_raw_always == true);
    CHECK(cfg.lint.statement.blocking_nonblocking_assignments == true);
    CHECK(cfg.lint.style.trailing_whitespace == true);
    CHECK(cfg.lint.naming.enable == true);
    CHECK(cfg.lint.naming.interface_pattern == ".*_intf$");
    CHECK(cfg.lint.naming.check_module_filename == true);
    CHECK(cfg.lint.naming.check_package_filename == true);
    CHECK(cfg.lint.naming.register_pattern == "^r_");

    CHECK(cfg.rtltree.show_instance_name == false);
    CHECK(cfg.rtltree.show_file == false);
    CHECK(cfg.autowire.group_by_instance == true);
    CHECK(cfg.autowire.sort_by_name == true);
    CHECK(cfg.autoarg.autoarg_on_save == true);
}

TEST_CASE("config: malformed TOML returns defaults", "[config]") {
    auto dir = make_temp_toml("[design]\nvcode = \"ok.f\"\ndefine = [\"A\",] @@@\n");
    Config cfg;
    std::string warning;
    ConfigWarning warning_detail;
    REQUIRE_NOTHROW(cfg = load_config(dir, &warning, &warning_detail));
    CHECK(cfg.compilation.background_compilation == false);
    CHECK(cfg.format.indent_size == 2);
    CHECK_FALSE(warning.empty());
    CHECK(warning.find("line 3, column") != std::string::npos);
    CHECK(warning_detail.path == dir / "lazyverilog.toml");
    CHECK(warning_detail.line == 3);
    CHECK(warning_detail.column > 0);
}

TEST_CASE("config: macro role conflicts are reported", "[config]") {
    auto dir = make_temp_toml(R"(
[format.macros]
statement_like = ["MY_MACRO"]
declaration_like = ["MY_MACRO"]
)");
    std::string warning;
    ConfigWarning warning_detail;
    Config cfg = load_config(dir, &warning, &warning_detail);
    (void)cfg;
    CHECK_FALSE(warning.empty());
    CHECK(warning.find("MY_MACRO") != std::string::npos);
    CHECK(warning.find("multiple role lists") != std::string::npos);
}

TEST_CASE("config: a built-in macro listed under another role says it is built in",
          "[config]") {
    auto dir = make_temp_toml(R"(
[format.macros]
statement_like = ["`uvm_object_utils"]
declaration_like = ["uvm_object_utils"]
)");
    std::string warning;
    ConfigWarning warning_detail;
    Config cfg = load_config(dir, &warning, &warning_detail);
    (void)cfg;
    // Repeating it under its own built-in role is not a conflict; moving it is.
    CHECK(warning.find("\"uvm_object_utils\" is a built-in declaration_like macro; "
                       "built-in roles cannot be changed (also listed under statement_like)") !=
          std::string::npos);
    CHECK(warning.find("multiple role lists") == std::string::npos);
}

TEST_CASE("config: no macro is whitespace-sensitive by default", "[config]") {
    // DV_CHECK_FATAL used to be; it is OpenTitan's, so projects list it themselves.
    CHECK(MacroOptions{}.whitespace_sensitive.empty());
}

TEST_CASE("config: invalid value types and integer ranges are reported", "[config]") {
    auto dir = make_temp_toml(R"(
[design]
vcode = true
define = ["RTL_SIM", 123, false]

[compilation]
background_compilation = "yes"

[format]
indent_size = 0
blank_lines_between_items = -1
default_indent_level_inside_outmost_block = 2
enable_format_on_save = "true"
tab_align = 1
column_limit = -1
format_off_comment_pattern = false
format_on_comment_pattern = 7
log_path = 99

[format.statement]
align = "true"
lhs_min_width = -1

[format.function_call]
break_policy = false
line_length = 0
space_before_paren = 1

[format.macros]
statement_like = "MY_MACRO"
declaration_like = ["OK_DECL", 42]

[lint]
enable = "true"

[lint.naming]
severity = true
module_pattern = 1
check_module_filename = "yes"

[rtltree]
show_file = 1

[autowire]
group_by_instance = "yes"

[autoff]
register_pattern = false

[autofunc]
indent_size = 0
use_named_arguments = "yes"

[autoinst]
use_named_arguments = 0
)");

    std::string warning;
    ConfigWarning warning_detail;
    Config cfg = load_config(dir, &warning, &warning_detail);

    auto has_error = [&](const std::string& needle) {
        return std::any_of(warning_detail.validation_errors.begin(),
                           warning_detail.validation_errors.end(),
                           [&](const std::string& err) {
                               return err.find(needle) != std::string::npos;
                           });
    };

    CHECK_FALSE(warning.empty());
    CHECK(warning.find("lazyverilog.toml value error(s)") != std::string::npos);
    CHECK(warning_detail.path == dir / "lazyverilog.toml");
    CHECK(warning_detail.line == 0);
    CHECK(warning_detail.column == 0);
    CHECK(warning_detail.validation_errors.size() >= 25);

    CHECK(has_error("[design].vcode: expected string or array of strings, got boolean"));
    CHECK(has_error("[design].define[1]: expected string, got integer"));
    CHECK(has_error("[design].define[2]: expected string, got boolean"));
    CHECK(has_error("[compilation].background_compilation: expected boolean, got string"));
    CHECK(has_error("[format].indent_size: integer 0 out of range [1, 64]"));
    CHECK(has_error("[format].default_indent_level_inside_outmost_block: integer 2 out of range [0, 1]"));
    CHECK(has_error("[format].format_off_comment_pattern: expected string, got boolean"));
    CHECK(has_error("[format.function_call].break_policy: expected string, got boolean"));
    CHECK(has_error("[format].column_limit: integer -1 out of range [0, 10000]"));
    CHECK(has_error("[format.function_call].line_length: removed, use [format].column_limit"));
    CHECK(has_error("[format.macros].statement_like: expected array of strings, got string"));
    CHECK(has_error("[format.macros].declaration_like[1]: expected string, got integer"));
    CHECK(has_error("[lint.naming].severity: expected string, got boolean"));
    CHECK(has_error("[rtltree].show_file: expected boolean, got integer"));
    CHECK(has_error("[autoff].register_pattern: expected string, got boolean"));
    CHECK(has_error("[autofunc].indent_size: integer 0 out of range [1, 64]"));

    // Invalid scalar/ranged options keep their safe defaults instead of
    // propagating bad values into formatter, linter, or background worker code.
    CHECK(cfg.design.vcode.empty());
    REQUIRE(cfg.design.define.size() == 1);
    CHECK(cfg.design.define[0] == "RTL_SIM");
    CHECK(cfg.compilation.background_compilation == false);
    CHECK(cfg.format.indent_size == 2);
    CHECK(cfg.format.default_indent_level_inside_outmost_block == 1);
    CHECK(cfg.format.macros.declaration_like.back() == "OK_DECL");
    CHECK(cfg.lint.enable == true);
    CHECK(cfg.lint.naming.severity == "warning");
    CHECK(cfg.rtltree.show_file == true);
    CHECK(cfg.autoff.register_pattern.empty());
    CHECK(cfg.autofunc.indent_size == 4);
    CHECK(cfg.autofunc.use_named_arguments == true);
    CHECK(has_error("[autoinst].use_named_arguments: expected boolean, got integer"));
    CHECK(cfg.autoinst.use_named_arguments == true);
}

TEST_CASE("config: [autoinst].use_named_arguments", "[config][autoinst-positional]") {
    ConfigWarning detail;
    std::string warning;
    const auto cfg = load_config(make_temp_toml("[autoinst]\nuse_named_arguments = false\n"),
                                 &warning, &detail);
    CHECK(detail.validation_errors.empty());
    CHECK(cfg.autoinst.use_named_arguments == false);
    CHECK(cfg.autofunc.use_named_arguments == true);

    // A section that is not a table is reported like every other one.
    CHECK(load_config(make_temp_toml("autoinst = false\n"), &warning, &detail)
              .autoinst.use_named_arguments == true);
    REQUIRE(detail.validation_errors.size() == 1);
    CHECK(detail.validation_errors[0].find("[autoinst]: expected table") == 0);
}

TEST_CASE("config: [design].vcode takes a filelist path or a list of filelist lines",
          "[config]") {
    // #218.  A string keeps its meaning (a filelist path); an array is lines.
    auto errors_of = [](const std::string& toml, Config& cfg) {
        ConfigWarning detail;
        std::string warning;
        cfg = load_config(make_temp_toml(toml), &warning, &detail);
        return detail.validation_errors;
    };
    Config cfg;
    CHECK(errors_of("[design]\nvcode = \"rtl/top.sv\"\n", cfg).empty());
    CHECK(cfg.design.vcode == "rtl/top.sv");
    CHECK(cfg.design.vcode_lines.empty());

    CHECK(errors_of("[design]\nvcode = [\"+incdir+inc\", \"rtl/*.sv\", \"-f ip.f\"]\n", cfg)
              .empty());
    CHECK(cfg.design.vcode.empty());
    CHECK(cfg.design.vcode_lines ==
          std::vector<std::string>{"+incdir+inc", "rtl/*.sv", "-f ip.f"});

    auto errors = errors_of("[design]\nvcode = [\"a.sv\", 1]\n", cfg);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0] == "[design].vcode[1]: expected string, got integer");
    CHECK(cfg.design.vcode_lines == std::vector<std::string>{"a.sv"});

    errors = errors_of("[design]\nvcode = []\n", cfg);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].starts_with("[design].vcode: empty array"));

    errors = errors_of("[design]\nvcode = 3\n", cfg);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0] == "[design].vcode: expected string or array of strings, got integer");
    CHECK(cfg.design.vcode.empty());
    CHECK(cfg.design.vcode_lines.empty());
}

TEST_CASE("config: [design] source and header extensions replace the defaults", "[config]") {
    // #215.  Any bad entry keeps the defaults whole.
    auto errors_of = [](const std::string& toml, Config& cfg) {
        ConfigWarning detail;
        std::string warning;
        cfg = load_config(make_temp_toml(toml), &warning, &detail);
        return detail.validation_errors;
    };
    const std::vector<std::string> default_sources{".sv", ".v"};
    const std::vector<std::string> default_headers{".svh", ".vh", ".svi"};
    Config cfg;
    CHECK(errors_of("[design]\n", cfg).empty());
    CHECK(cfg.design.source_extensions == default_sources);
    CHECK(cfg.design.header_extensions == default_headers);

    CHECK(errors_of("[design]\nsource_extensions = [\".sv\", \".sverilog\"]\n"
                    "header_extensions = [\".svh\", \".vinc\"]\n",
                    cfg)
              .empty());
    CHECK(cfg.design.source_extensions == std::vector<std::string>{".sv", ".sverilog"});
    CHECK(cfg.design.header_extensions == std::vector<std::string>{".svh", ".vinc"});

    auto errors = errors_of("[design]\nsource_extensions = [\".sv\", \"v\"]\n", cfg);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0] == "[design].source_extensions[1]: \"v\" must start with '.', e.g. \".sv\"");
    CHECK(cfg.design.source_extensions == default_sources);

    errors = errors_of("[design]\nheader_extensions = [\".\"]\n", cfg);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0] == "[design].header_extensions[0]: \".\" needs a name after '.', e.g. \".sv\"");
    CHECK(cfg.design.header_extensions == default_headers);

    // Each entry becomes the watcher glob "**/*" + ext, so no glob syntax.
    for (const char* bad : {".s*", ".s?", ".[sv]", ".{sv,v}", ".a/b", ".a\\\\b", ".a,b",
                            ".a b", ".a\\tb"}) {
        INFO(bad);
        errors = errors_of(std::string("[design]\nsource_extensions = [\".sv\", \"") + bad +
                               "\"]\n",
                           cfg);
        REQUIRE(errors.size() == 1);
        CHECK(errors[0].starts_with("[design].source_extensions[1]: "));
        CHECK(errors[0].ends_with("may not contain wildcards, brackets, braces, slashes, "
                                  "commas, whitespace or control characters"));
        CHECK(cfg.design.source_extensions == default_sources);
    }

    errors = errors_of("[design]\nsource_extensions = []\n", cfg);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].starts_with("[design].source_extensions: empty array"));
    CHECK(cfg.design.source_extensions == default_sources);

    errors = errors_of("[design]\nheader_extensions = [\".svh\", 1]\n", cfg);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0] == "[design].header_extensions[1]: expected string, got integer");
    CHECK(cfg.design.header_extensions == default_headers);

    errors = errors_of("[design]\nsource_extensions = \".sv\"\n", cfg);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0] == "[design].source_extensions: expected array of strings, got string");
    CHECK(cfg.design.source_extensions == default_sources);
}

TEST_CASE("config: a malformed file reports its line and column", "[config]") {
    // load_config() reads the file itself now instead of handing the path to
    // toml::parse_file() after a separate exists() -- the stat answered nothing
    // the read does not, and it opened a window where the file could be written
    // between the two, which is exactly the moment a config reload runs.
    //
    // What must survive that is the diagnostic: the position comes from the
    // parser's view of the text, and the path is carried alongside it.
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_config_parse_error";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
        std::ofstream out(dir / "lazyverilog.toml");
        out << "[design]\nvcode = \n";
    }

    std::string warning;
    ConfigWarning detail;
    load_config(dir, &warning, &detail);

    CHECK(warning.find("parse error") != std::string::npos);
    CHECK(warning.find("line 2") != std::string::npos);
    CHECK(detail.path == dir / "lazyverilog.toml");
    CHECK(detail.line == 2);

    std::filesystem::remove_all(dir);
}

TEST_CASE("config: a directory with no config is not an error", "[config]") {
    const auto dir = std::filesystem::temp_directory_path() / "lazyverilog_config_absent";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    std::string warning = "stale";
    ConfigWarning detail;
    const auto cfg = load_config(dir, &warning, &detail);

    CHECK(warning.empty());
    CHECK(cfg.design.vcode.empty());

    std::filesystem::remove_all(dir);
}
