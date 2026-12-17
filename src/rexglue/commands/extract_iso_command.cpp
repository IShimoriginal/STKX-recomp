/**
 * @file        rexglue/commands/extract_iso_command.cpp
 * @brief       Xbox 360 ISO / GOD extraction command implementation
 *
 * @copyright   Copyright (c) 2026 Tom Clay
 * @license     BSD 3-Clause License
 */

#include "extract_iso_command.h"
#include "../ui/ui.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <CLI/CLI.hpp>
#include <fmt/format.h>

#include <rex/filesystem/device.h>
#include <rex/filesystem/devices/disc_image_device.h>
#include <rex/filesystem/devices/stfs_container_device.h>
#include <rex/filesystem/file.h>
#include <rex/logging.h>

namespace rexglue::cli {

namespace {

namespace fs = std::filesystem;

struct ExtractArgs {
  std::string input_path;
  std::string output_dir = "game_root";
};

struct ExtractStats {
  uint64_t files_written = 0;
  uint64_t dirs_created = 0;
  uint64_t bytes_written = 0;
  uint64_t total_files = 0;
  uint64_t total_bytes = 0;
};

constexpr size_t kReadChunkSize = 4 * 1024 * 1024;  // 4 MiB

std::string ToLowerAscii(std::string s) {
  for (char& ch : s) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return s;
}

bool HasIsoExtension(const fs::path& path) {
  return ToLowerAscii(path.extension().string()) == ".iso";
}

bool EndsWithNoCase(const std::string& str, const std::string& suffix) {
  if (str.size() < suffix.size()) {
    return false;
  }
  return ToLowerAscii(str.substr(str.size() - suffix.size())) == ToLowerAscii(suffix);
}

std::optional<fs::path> FindGodHeaderInDir(const fs::path& dir, int depth) {
  if (depth > 3) {
    return std::nullopt;
  }
  std::error_code ec;
  std::vector<fs::path> subdirs;
  std::vector<fs::path> priority_subdirs;

  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (ec) {
      break;
    }
    const auto& p = entry.path();
    const std::string name = p.filename().string();
    if (entry.is_directory(ec)) {
      // Skip *.data directories containing Data0000..DataXXXX fragments
      if (EndsWithNoCase(name, ".data")) {
        continue;
      }
      if (name == "00007000" || name == "00004000") {
        priority_subdirs.push_back(p);
      } else {
        subdirs.push_back(p);
      }
    } else if (entry.is_regular_file(ec)) {
      fs::path data_dir = p;
      data_dir += ".data";
      if (fs::exists(data_dir, ec) && fs::is_directory(data_dir, ec)) {
        if (rex::filesystem::StfsContainerDevice::ReadPackageHeader(p)) {
          return p;
        }
      }
    }
  }

  for (const auto& sub : priority_subdirs) {
    if (auto found = FindGodHeaderInDir(sub, depth + 1)) {
      return found;
    }
  }
  for (const auto& sub : subdirs) {
    if (auto found = FindGodHeaderInDir(sub, depth + 1)) {
      return found;
    }
  }
  return std::nullopt;
}

void CountEntries(const rex::filesystem::Entry* entry, ExtractStats& stats) {
  for (const auto& child : entry->children()) {
    if (child->attributes() & rex::filesystem::kFileAttributeDirectory) {
      CountEntries(child.get(), stats);
    } else {
      stats.total_files++;
      stats.total_bytes += child->size();
    }
  }
}

Result<void> WriteVfsFile(rex::filesystem::Entry* entry, const fs::path& dest_path,
                          std::vector<uint8_t>& buffer, ExtractStats& stats) {
  rex::filesystem::File* vfs_file = nullptr;
  rex::X_STATUS status =
      entry->Open(static_cast<uint32_t>(rex::filesystem::FileAccess::kGenericRead), &vfs_file);
  if (XFAILED(status) || !vfs_file) {
    return rex::Err(rex::ErrorCategory::IO,
                    fmt::format("Failed to open VFS file {} (status={:#x})", entry->path(),
                                status));
  }

  struct FileGuard {
    rex::filesystem::File* f;
    ~FileGuard() {
      if (f) {
        f->Destroy();
      }
    }
  } guard{vfs_file};

  std::ofstream out(dest_path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return rex::Err(rex::ErrorCategory::IO,
                    fmt::format("Failed to open output file for writing: {}", dest_path.string()));
  }

  const size_t total_size = entry->size();
  size_t offset = 0;
  while (offset < total_size) {
    const size_t to_read = std::min(buffer.size(), total_size - offset);
    size_t bytes_read = 0;
    status = vfs_file->ReadSync(std::span<uint8_t>(buffer.data(), to_read), offset, &bytes_read);
    if (XFAILED(status)) {
      return rex::Err(rex::ErrorCategory::IO,
                      fmt::format("Read error in {} at offset {} (status={:#x})", entry->path(),
                                  offset, status));
    }
    if (bytes_read == 0) {
      break;
    }
    out.write(reinterpret_cast<const char*>(buffer.data()),
              static_cast<std::streamsize>(bytes_read));
    if (!out.good()) {
      return rex::Err(rex::ErrorCategory::IO,
                      fmt::format("Write error while extracting {}", dest_path.string()));
    }
    offset += bytes_read;
  }

  out.close();
  if (!out.good()) {
    return rex::Err(rex::ErrorCategory::IO,
                    fmt::format("Failed to flush output file {}", dest_path.string()));
  }

  stats.files_written++;
  stats.bytes_written += offset;

  if (stats.files_written == 1 || stats.files_written == stats.total_files ||
      (stats.files_written % 50) == 0) {
    const double pct = stats.total_bytes > 0
                           ? (static_cast<double>(stats.bytes_written) * 100.0 /
                              static_cast<double>(stats.total_bytes))
                           : 100.0;
    REXLOG_INFO("Extracting [{}/{}] ({:.1f}%): {}", stats.files_written, stats.total_files, pct,
                entry->path());
  }

  return rex::Ok();
}

Result<void> ExtractEntryRecursive(rex::filesystem::Entry* entry, const fs::path& target_dir,
                                   std::vector<uint8_t>& buffer, ExtractStats& stats) {
  std::error_code ec;
  fs::create_directories(target_dir, ec);
  if (ec) {
    return rex::Err(rex::ErrorCategory::IO,
                    fmt::format("Failed to create directory {}: {}", target_dir.string(),
                                ec.message()));
  }

  for (const auto& child : entry->children()) {
    const fs::path child_dest = target_dir / fs::u8path(child->name());
    if (child->attributes() & rex::filesystem::kFileAttributeDirectory) {
      fs::create_directories(child_dest, ec);
      if (ec) {
        return rex::Err(rex::ErrorCategory::IO,
                        fmt::format("Failed to create directory {}: {}", child_dest.string(),
                                    ec.message()));
      }
      stats.dirs_created++;
      if (auto res = ExtractEntryRecursive(child.get(), child_dest, buffer, stats); !res) {
        return res;
      }
    } else {
      if (auto res = WriteVfsFile(child.get(), child_dest, buffer, stats); !res) {
        return res;
      }
    }
  }
  return rex::Ok();
}

}  // namespace

Result<void> ExtractGame(const std::string& input_path_str, const std::string& output_dir_str,
                         const CliContext& /*ctx*/) {
  std::error_code ec;
  const fs::path input_path = fs::absolute(fs::u8path(input_path_str), ec);
  if (ec || !fs::exists(input_path, ec)) {
    return rex::Err(rex::ErrorCategory::IO,
                    fmt::format("Input path not found: {}", input_path_str));
  }

  const fs::path output_dir = fs::absolute(fs::u8path(output_dir_str), ec);
  if (ec) {
    return rex::Err(rex::ErrorCategory::IO,
                    fmt::format("Invalid output directory: {}", output_dir_str));
  }

  std::unique_ptr<rex::filesystem::Device> device;
  std::string format_label;
  fs::path resolved_source = input_path;

  if (fs::is_directory(input_path, ec)) {
    if (auto god_header = FindGodHeaderInDir(input_path, 0)) {
      resolved_source = *god_header;
      REXLOG_INFO("Detected GOD package header: {}", resolved_source.string());
    } else {
      REXLOG_INFO("Scanning directory for Xbox 360 GOD/STFS package: {}", input_path.string());
    }
    format_label = "Xbox 360 GOD / STFS";
    device = std::make_unique<rex::filesystem::StfsContainerDevice>("\\Device\\Cdrom0",
                                                                    resolved_source);
  } else if (fs::is_regular_file(input_path, ec)) {
    if (HasIsoExtension(input_path)) {
      format_label = "Xbox 360 ISO (GDFX/XDVDFS)";
      device = std::make_unique<rex::filesystem::DiscImageDevice>("\\Device\\Cdrom0", input_path);
    } else if (rex::filesystem::StfsContainerDevice::ReadPackageHeader(input_path)) {
      format_label = "Xbox 360 GOD / STFS";
      device = std::make_unique<rex::filesystem::StfsContainerDevice>("\\Device\\Cdrom0",
                                                                      input_path);
    } else {
      format_label = "Xbox 360 ISO (GDFX/XDVDFS)";
      device = std::make_unique<rex::filesystem::DiscImageDevice>("\\Device\\Cdrom0", input_path);
    }
  } else {
    return rex::Err(rex::ErrorCategory::IO,
                    fmt::format("Unsupported input path: {}", input_path.string()));
  }

  REXLOG_INFO("Opening {}: {}", format_label, resolved_source.string());
  if (!device->Initialize()) {
    return rex::Err(
        rex::ErrorCategory::IO,
        fmt::format("Failed to parse {} (make sure it is a valid Xbox 360 ISO or GOD package): {}",
                    format_label, resolved_source.string()));
  }

  auto* root = device->ResolvePath("");
  if (!root) {
    return rex::Err(rex::ErrorCategory::IO, "Image/package has no root directory");
  }

  ExtractStats stats;
  CountEntries(root, stats);

  std::vector<ui::KeyValueRow> info_rows = {
      {"Format", format_label},
      {"Source", resolved_source.string()},
      {"Output", output_dir.string()},
      {"Files", fmt::format("{}", stats.total_files)},
      {"Total Size",
       fmt::format("{:.2f} MiB", static_cast<double>(stats.total_bytes) / (1024.0 * 1024.0))},
  };
  ui::KeyValueBlock("Xbox 360 Package", info_rows);

  std::vector<uint8_t> buffer(kReadChunkSize);
  if (auto res = ExtractEntryRecursive(root, output_dir, buffer, stats); !res) {
    return res;
  }

  const fs::path xex_path = output_dir / "default.xex";
  if (!fs::exists(xex_path, ec)) {
    REXLOG_WARN("Extraction finished, but default.xex was not found in {}", output_dir.string());
  } else {
    REXLOG_INFO("Verified default.xex in {}", output_dir.string());
  }

  REXLOG_INFO("Extracted {} files ({} directories, {:.2f} MiB) to {}", stats.files_written,
              stats.dirs_created,
              static_cast<double>(stats.bytes_written) / (1024.0 * 1024.0), output_dir.string());
  return rex::Ok();
}

Result<void> ExtractIso(const std::string& iso_path_str, const std::string& output_dir_str,
                        const CliContext& ctx) {
  return ExtractGame(iso_path_str, output_dir_str, ctx);
}

void RegisterExtract(CLI::App& parent, const CliContext& ctx, DeferredAction& pending) {
  auto args = std::make_shared<ExtractArgs>();
  auto* sub =
      parent
          .add_subcommand("extract",
                          "Extract an Xbox 360 ISO image or GOD folder to a game_root folder")
          ->fallthrough();
  sub->add_option("input", args->input_path,
                  "Path to an Xbox 360 .iso file, GOD folder (e.g. 474507D1), or GOD header file")
      ->required()
      ->type_name("PATH");
  sub->add_option("output", args->output_dir, "Destination directory (default: game_root)")
      ->type_name("DIR");

  sub->callback([args, &ctx, &pending]() {
    pending = [args, &ctx]() -> Result<void> {
      return ExtractGame(args->input_path, args->output_dir, ctx);
    };
  });
}

void RegisterExtractIso(CLI::App& parent, const CliContext& ctx, DeferredAction& pending) {
  auto args = std::make_shared<ExtractArgs>();
  auto* sub =
      parent.add_subcommand("extract-iso", "Extract an Xbox 360 ISO image to a game_root folder")
          ->fallthrough();
  sub->add_option("iso", args->input_path, "Path to the Xbox 360 .iso image")
      ->required()
      ->type_name("PATH");
  sub->add_option("output", args->output_dir, "Destination directory (default: game_root)")
      ->type_name("DIR");

  sub->callback([args, &ctx, &pending]() {
    pending = [args, &ctx]() -> Result<void> {
      return ExtractGame(args->input_path, args->output_dir, ctx);
    };
  });
}

}  // namespace rexglue::cli
