// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include "agycm/config.hpp"

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace agycm {

struct SyncReport {
    bool desktop_hook_installed = false;
    std::string env_script_path;
    std::vector<std::string> rc_files_updated;
    std::string ca_bundle_path;
    bool cli_settings_synced = false;
    std::string cli_settings_path;
    bool ide_settings_synced = false;
    std::string ide_settings_path;
    bool plugin_installed = false;
    std::string plugin_dir;
    bool settings_changed = false;
    std::vector<std::string> notes;
};

[[nodiscard]] std::filesystem::path default_plugin_install_dir();
[[nodiscard]] std::filesystem::path default_systemd_unit_path();

[[nodiscard]] std::expected<SyncReport, std::string> apply_antigravity_sync(
    const Config& cfg, const std::filesystem::path& config_dir = default_config_dir());

[[nodiscard]] std::expected<SyncReport, std::string> remove_antigravity_sync(
    const Config& cfg, const std::filesystem::path& config_dir = default_config_dir());

[[nodiscard]] std::expected<std::filesystem::path, std::string> install_antigravity_plugin(
    const Config& cfg,
    const std::filesystem::path& binary_path,
    const std::filesystem::path& plugin_dir = default_plugin_install_dir());

[[nodiscard]] std::expected<std::filesystem::path, std::string> write_systemd_user_service(
    const std::filesystem::path& binary_path,
    const std::filesystem::path& config_path = default_config_path());

[[nodiscard]] JsonValue sync_report_to_json(const SyncReport& rep);

}  // namespace agycm
