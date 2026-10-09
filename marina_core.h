// Copyright (c) 2026 MariaDB Foundation
// Copyright (c) 2026 Frederic Descamps
// SPDX-License-Identifier: GPL-2.0-only

#pragma once
#include <functional>
#include <string>
#include <vector>
namespace marina {
struct Repo_entry {
  std::string catalog, name, repository, version, mysql_version, architecture;
  std::string soname, download_url, sha256, archive_type, archive_member;
  std::string plugin_types, license, maturity, description, dependencies,
      message;
  std::string kind, plugin_names;
  // Set by Marina staff during review; signed with the rest of the entry.
  std::string certification, foundry_build;
};
struct Runtime_info {
  bool loaded = false;
  std::string version, types, license;
  std::vector<std::string> plugin_names;
};
struct Host {
  std::string plugin_dir, server_version;
  std::vector<std::string> config_files;
  std::function<bool(const char*, const Repo_entry&, std::string*)> load;
  // Optional transport injection for embedding/tests; production leaves this
  // empty.
  std::function<bool(const std::string&, size_t, std::string*, std::string*)>
      download;
  // Must throw on registry failure; a failed query must never mean "unloaded".
  std::function<Runtime_info(const std::string&)> runtime;
};
void configure(Host host);
bool refresh_catalog(std::string* error);
bool action(const std::string& operation, const std::string& name,
            const std::string& catalog, std::string* result);
std::vector<Repo_entry> snapshot();
Runtime_info runtime_info(const std::string& soname);
bool installed_info(const std::string& soname, std::string* version);
bool is_compatible(const Repo_entry& entry);
std::string message();
void set_timeouts(unsigned long connect, unsigned long transfer);
// Takes a Repo_conflict_policy value: 0 ERROR, 1 NEWEST, 2 FIRST.
void set_conflict_policy(unsigned long policy);
}  // namespace marina
