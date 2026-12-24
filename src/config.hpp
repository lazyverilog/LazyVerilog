#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct DesignConfig {
    std::string vcode;               // .f filelist path (`vcode = "x.f"`)
    // `vcode = [...]`: each item is one filelist line, relative to the toml.
    // At most one of `vcode` and `vcode_lines` is set.
    std::vector<std::string> vcode_lines;
    std::vector<std::string> define; // preprocessor defines
    // What the server treats as a design source or a header, by file name
    // suffix (#215); see classify_hdl_path() in filelist.hpp.
    std::vector<std::string> source_extensions{".sv", ".v"};
    std::vector<std::string> header_extensions{".svh", ".vh", ".svi"};
};

struct CompilationConfig {
    bool background_compilation{false};
};

struct InlayHintConfig {
    bool enable{true};
    // The formal's name before a positional argument of a call in a class.
    bool argument_names{true};
};

struct FoldingConfig {
    bool enable{true};
};

struct StatementOptions {
    bool align{false};
    bool align_adaptive{false};
    int lhs_min_width{1};
    bool begin_newline{false};
    bool wrap_end_else_clauses{true};
};

// Alignment is opt-in.  When it is on, the built-in widths are modest and
// adaptive: the old 10/20/20/30/30 fixed columns padded `input logic clk,` out
// to column ~110 before its comma for anyone who had not set them.
struct PortDeclarationOptions {
    bool align{false};
    bool align_adaptive{true};
    int section1_min_width{12};
    int section2_min_width{12};
    int section3_min_width{12};
    int section4_min_width{12};
    int section5_min_width{12};
};

struct VarDeclarationOptions {
    bool align{false};
    bool align_adaptive{false};
    int section1_min_width{0};
    int section2_min_width{30};
    int section3_min_width{30};
    int section4_min_width{0};
};

struct InstanceOptions {
    bool align{false};
    int port_indent_level{1};
    int instance_port_name_width{1};
    int instance_port_between_paren_width{0};
    bool align_adaptive{false};
    bool space_inside_paren{false};
    std::string parameter_layout{"block"}; // "block" | "hanging"
    int instance_parameter_name_width{1};
    int instance_parameter_between_paren_width{0};
};

struct FunctionOptions {
    std::string break_policy{"auto"};
    int arg_count{-1};
    std::string layout{"block"};
    bool space_before_paren{false};
    bool space_inside_paren{false};
};

struct FunctionDeclarationOptions {
    std::string layout{"block"};
    bool space_before_paren{false};
};

struct ModuleOptions {
    bool non_ansi_port_per_line_enabled{false};
    int non_ansi_port_per_line{1};
    bool non_ansi_port_max_line_length_enabled{false};
    int non_ansi_port_max_line_length{80};
    std::string parameter_layout{"block"};
};

struct EnumOptions {
    bool align{false};
    bool align_adaptive{false};
    int enum_name_min_width{1};
    int enum_value_min_width{0};
};

struct ModportOptions {
    bool align{false};
    bool align_adaptive{false};
    int direction_min_width{1};
    int signal_min_width{0};
};

struct SpacingOptions {
    bool control_keyword_space{true};
    bool space_inside_parens{false};
    bool space_inside_dimension_brackets{false};
    std::string binary_operator_spacing{"both"};
    std::string dimension_binary_operator_spacing{"none"};
    std::string semicolon_spacing{"after"};
    std::string range_colon_spacing{"none"};
    std::string indexed_part_select_spacing{"both"};
    std::string procedural_event_control_at_spacing{"before"};
    bool space_inside_event_control_parens{false};
    std::string assignment_operator_spacing{"both"};
};

struct MacroOptions {
    std::vector<std::string> object_like_expr;
    std::vector<std::string> function_like_expr;
    std::vector<std::string> statement_like{
        "uvm_info",
        "uvm_warning",
        "uvm_error",
        "uvm_fatal",
        "uvm_create",
        "uvm_create_on",
        "uvm_send",
        "uvm_send_pri",
        "uvm_rand_send",
        "uvm_rand_send_with",
        "uvm_rand_send_pri",
        "uvm_rand_send_pri_with",
        "uvm_do",
        "uvm_do_with",
        "uvm_do_on",
        "uvm_do_on_with",
        "uvm_do_pri",
        "uvm_do_pri_with",
        "uvm_do_on_pri",
        "uvm_do_on_pri_with",
        "uvm_field_int",
        "uvm_field_enum",
        "uvm_field_object",
        "uvm_field_array_int",
        "uvm_field_array_object",
        "uvm_field_queue_int",
        "uvm_field_queue_object",
        "uvm_field_string"};
    std::vector<std::string> declaration_like{
        "uvm_object_utils",          "uvm_component_utils",
        "uvm_object_param_utils",    "uvm_component_param_utils",
        "uvm_sequence_utils"};
    std::vector<std::string> control_flow_like;
    // Macros that expand to a statement's end, e.g. `` `define SEMI ; ``.
    std::vector<std::string> statement_terminator_like;
    std::vector<std::string> block_begin_like{
        "uvm_object_utils_begin",       "uvm_component_utils_begin",
        "uvm_object_param_utils_begin", "uvm_component_param_utils_begin",
        "uvm_sequence_utils_begin"};
    std::vector<std::string> block_end_like{
        "uvm_object_utils_end", "uvm_component_utils_end", "uvm_object_param_utils_end",
        "uvm_component_param_utils_end", "uvm_sequence_utils_end"};
    std::vector<std::string> whitespace_sensitive;
};

struct FormatOptions {
    int indent_size{2};
    int blank_lines_between_items{1};
    int default_indent_level_inside_outmost_block{1};
    bool tab_align{false};
    // The widest a line may be, indentation included: every statement line
    // past it is broken by the cost search (formatter_line_breaker.hpp), at
    // its operators, `=` and lists.  0, the default: no limit.
    int column_limit{0};
    // column_limit as passes compare widths with it: no limit is a width no
    // line reaches, small enough that adding to it cannot overflow.
    int line_limit() const { return column_limit > 0 ? column_limit : 1 << 28; }
    // Whether lines have a limit at all (column_limit > 0).
    bool has_line_limit() const { return column_limit > 0; }
    bool enable_format_on_save{false};
    std::string format_off_comment_pattern{R"(//\s*verilog[-_]format\s*:\s*off\b)"};
    std::string format_on_comment_pattern{R"(//\s*verilog[-_]format\s*:\s*on\b)"};
    std::string log_path;
    StatementOptions statement;
    PortDeclarationOptions port_declaration;
    VarDeclarationOptions var_declaration;
    InstanceOptions instance;
    FunctionOptions function_call;
    FunctionDeclarationOptions function_declaration;
    ModuleOptions module;
    EnumOptions enum_declaration;
    ModportOptions modport;
    SpacingOptions spacing;
    MacroOptions macros;
};

struct LintRuleConfig {
    bool enable{false};
    std::string severity{"warning"};
};

struct NamingConfig : LintRuleConfig {
    std::string module_pattern;
    std::string input_port_pattern;
    std::string output_port_pattern;
    std::string signal_pattern;
    std::string interface_pattern;
    std::string struct_pattern;
    std::string union_pattern;
    std::string enum_pattern;
    std::string parameter_pattern;
    std::string localparam_pattern;
    std::string register_pattern;
    bool check_module_filename{false};
    bool check_package_filename{false};
};

struct ModuleLintConfig : LintRuleConfig {
    bool one_module_per_file{false};
};

struct InstanceLintConfig : LintRuleConfig {
    std::string module_instantiation_style; // "positional" | "named" | "both" | ""
    bool stale_instance_diagnostic{false};
};

struct StatementLintConfig : LintRuleConfig {
    bool case_missing_default{false};
    bool latch_inference_detection{false};
    bool explicit_begin{false};
    bool no_raw_always{false};
    bool blocking_nonblocking_assignments{false};
};

struct FunctionLintConfig : LintRuleConfig {
    bool functions_automatic{false};
    std::string function_call_style; // "positional" | "named" | "both" | ""
    bool explicit_function_lifetime{false};
    bool explicit_task_lifetime{false};
};

struct StyleLintConfig {
    bool trailing_whitespace{false};
};

struct LintConfig {
    bool enable{true};
    NamingConfig naming;
    ModuleLintConfig module;
    InstanceLintConfig instance;
    StatementLintConfig statement;
    FunctionLintConfig function;
    StyleLintConfig style;
};

struct RtltreeOptions {
    bool show_instance_name{true};
    bool show_file{true};
};

struct AutoargOptions {
    bool autoarg_on_save{false};
};

struct AutowireOptions {
    bool group_by_instance{false};
    bool sort_by_name{false};
};

struct AutoinstOptions {
    bool use_named_arguments{true};
};

struct AutoFuncOptions {
    int indent_size{4};
    bool use_named_arguments{true};
};

struct AutoffOptions {
    std::string register_pattern;
};

struct ConfigWarning {
    std::filesystem::path path;
    uint32_t line{0};   // 1-based; 0 when unavailable
    uint32_t column{0}; // 1-based; 0 when unavailable
    std::string message;
    // Individual validation failures for callers that want structured config
    // feedback instead of parsing the human-readable aggregate message above.
    // Parse errors keep this empty because toml++ currently reports them as one
    // diagnostic with source location information.
    std::vector<std::string> validation_errors;
};

struct Config {
    DesignConfig design;
    CompilationConfig compilation;
    InlayHintConfig inlay_hint;
    FoldingConfig folding;
    FormatOptions format;
    LintConfig lint;
    RtltreeOptions rtltree;
    AutoargOptions autoarg;
    AutowireOptions autowire;
    AutoinstOptions autoinst;
    AutoFuncOptions autofunc;
    AutoffOptions autoff;
};

/// Load lazyverilog.toml from root directory. Returns defaults if not found.
/// Unknown keys and sections are ignored and reported as validation errors. On TOML syntax error, returns defaults
/// and sets *warning to a human-readable message (if warning != nullptr).
/// If warning_detail is provided, it receives the TOML source position when available.
Config load_config(const std::filesystem::path& root, std::string* warning = nullptr,
                   ConfigWarning* warning_detail = nullptr);

/// Walk up from `start` (file or directory) looking for lazyverilog.toml.
/// Returns the directory containing it, or empty path if not found.
std::filesystem::path find_config_root(const std::filesystem::path& start);
