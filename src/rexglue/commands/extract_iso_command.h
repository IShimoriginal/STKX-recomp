/**
 * @file        rexglue/commands/extract_iso_command.h
 * @brief       Xbox 360 ISO / GOD extraction command interface
 *
 * @copyright   Copyright (c) 2026 Tom Clay
 * @license     BSD 3-Clause License
 */

#pragma once

#include "../cli_utils.h"

#include <string>

#include <rex/result.h>

namespace CLI {
class App;
}

namespace rexglue::cli {

using rex::Result;

Result<void> ExtractGame(const std::string& input_path, const std::string& output_dir,
                         const CliContext& ctx);

Result<void> ExtractIso(const std::string& iso_path, const std::string& output_dir,
                        const CliContext& ctx);

void RegisterExtract(CLI::App& parent, const CliContext& ctx, DeferredAction& pending);
void RegisterExtractIso(CLI::App& parent, const CliContext& ctx, DeferredAction& pending);

}  // namespace rexglue::cli
