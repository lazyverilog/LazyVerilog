#pragma once

#include "analyzer.hpp"
#include <string>
#include <vector>

/// Helpers for the interactive Connect / Interface Neovim commands.
///
/// These functions deliberately return already-serialized JSON because the
/// server's executeCommand implementation mostly emits command-specific JSON
/// strings manually. Keeping that boundary here avoids leaking LspCpp protocol
/// types into the feature logic and makes the code easy to unit-test by parsing
/// the returned JSON if needed.
/// The ports of the module @p name and its instances in the hierarchy, to choose from:
/// `{"ports":[..],"instances":[{"inst_name","module_name","hierarchical_path"}]}`.
std::string connect_module_json(const Analyzer& analyzer, const std::string& uri,
                                const std::string& name);
/// The instances a connection of these two passes through, each with its ports, in the
/// order connect_apply takes the names of theirs: from the end up.
/// `{"source":[{"module_name","hierarchical_path","ports"}],"dest":[..]}`.
std::string connect_route_json(const Analyzer& analyzer, const std::string& uri,
                               const std::string& source_path, const std::string& dest_path);
std::string connect_apply_preview_json(const Analyzer& analyzer, const std::string& uri,
                                       const std::string& source_path,
                                       const std::string& source_port,
                                       const std::string& dest_path,
                                       const std::string& dest_port,
                                       const std::string& wire_name,
                                       const std::vector<std::string>& source_boundary_ports = {},
                                       const std::vector<std::string>& dest_boundary_ports = {});
std::string connect_apply_edit_json(const Analyzer& analyzer, const std::string& uri,
                                    const std::string& source_path,
                                    const std::string& source_port,
                                    const std::string& dest_path,
                                    const std::string& dest_port,
                                    const std::string& wire_name,
                                    const std::vector<std::string>& source_boundary_ports = {},
                                    const std::vector<std::string>& dest_boundary_ports = {});

std::string interface_json(const Analyzer& analyzer, const std::string& uri,
                           const std::string& inst1_name, const std::string& inst2_name);
std::string single_interface_json(const Analyzer& analyzer, const std::string& uri,
                                  const std::string& inst_name);
std::string interface_connect_edit_json(const Analyzer& analyzer, const std::string& uri,
                                        const std::string& inst1_name,
                                        const std::string& inst2_name,
                                        const std::string& inst1_port,
                                        const std::string& inst2_port,
                                        const std::string& wire_name,
                                        const std::string& wire_type);
std::string interface_disconnect_edit_json(const Analyzer& analyzer, const std::string& uri,
                                           const std::string& inst1_name,
                                           const std::string& inst2_name,
                                           const std::string& inst1_port,
                                           const std::string& inst2_port,
                                           const std::string& signal_name);
