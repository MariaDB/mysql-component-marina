// Copyright (c) 2026 MariaDB Foundation
// Copyright (c) 2026 Frederic Descamps
// SPDX-License-Identifier: GPL-2.0-only

#pragma once
// The component's version, in its metadata and in download reports.
#define MARINA_COMPONENT_VERSION "0.3.0"
#include <functional>
#include <map>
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
  // trust is the catalog's own label: verified, screened, community, or
  // commercial.
  std::string trust, foundry_build;
  // The Marina catalog that first published the build, when this catalog
  // got it from another one through a Proxy or Cherry pick source.
  std::string origin, origin_url;
  // An encrypted build: encryption names the cipher ("aes-256-gcm"), key_id
  // the license key it needs, and plain_sha256 the checksum of the decrypted
  // download; sha256 is the checksum of the encrypted file.
  std::string encryption, key_id, plain_sha256;
  // The Minisign key line of the federated catalog that signed this entry;
  // empty for a configured catalog.
  std::string signer_key;
  // The build's statement and its Minisign signature, made with the
  // catalog's key, which marina_tool verifies (see tool/marina_tool.h).
  std::string build_signature;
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
  // Optional installer injection for tests (arguments, message, error); see
  // tool/marina_tool.h. Production leaves this empty: marina_tool runs.
  std::function<bool(const std::vector<std::string>&, std::string*,
                     std::string*)>
      tool;
  // Must throw on registry failure; a failed query must never mean "unloaded".
  std::function<Runtime_info(const std::string&)> runtime;
  // The server's @@server_uuid, sent to catalogs that announce a download
  // tracker (see set_download_tracking()).
  std::string server_uuid;
  // Optional: tests see the Marina-* headers of each catalog fetch that
  // sends them.
  std::function<void(const std::string&, const std::vector<std::string>&)>
      sent_headers;
  // Optional transport for download reports (tracker, JSON body, error);
  // production posts them.
  std::function<bool(const std::string&, const std::string&, std::string*)>
      report;
  // Optional: where a failed report is logged as a warning.
  std::function<void(const std::string&)> warning;
};
void configure(Host host);
bool refresh_catalog(std::string* error);
bool action(const std::string& operation, const std::string& name,
            const std::string& catalog, std::string* result);
std::vector<Repo_entry> snapshot();
Runtime_info runtime_info(const std::string& soname);
bool installed_info(const std::string& soname, std::string* version);
// Whether `entry` is the build Marina installed for its library: the catalog,
// version, and checksum recorded at install time. Several catalog entries can
// share a library file; only this one is the installed build.
bool installed_build(const Repo_entry& entry);
bool is_compatible(const Repo_entry& entry);
std::string message();
void set_timeouts(unsigned long connect, unsigned long transfer);
// Takes a Repo_conflict_policy value: 0 ERROR, 1 NEWEST, 2 FIRST.
void set_conflict_policy(unsigned long policy);
// How a federated catalog's trust labels are read: 0 LOCAL_KEYS (kept only
// when its key is in the trusted-keys directory), 1 ALL, 2 NONE.
void set_trust_policy(unsigned long policy);
// The directory of Minisign public keys (*.pub) read at each refresh.
void set_trusted_keys_dir(const std::string& dir);
// The directory of license keys for encrypted builds, one "<key_id>.key"
// file per key, read at each install or update.
void set_license_dir(const std::string& dir);
// License keys held in memory, by key_id (the raw 32-byte key), used before
// any key file; an agent sets the ones its task carries, then clears them.
void set_license_keys(const std::map<std::string, std::string>& keys);
// Download tracking (the catalog protocol's "Download tracking"): when on,
// a catalog whose last verified copy announces a download_tracker gets the
// server's identity in Marina-* headers and a report of each install and
// update. Off unless set.
void set_download_tracking(bool on);
// Reports go to a thread of their own once started; before, or after
// stop_reporter(), they are posted at once (tests).
void start_reporter();
void stop_reporter();
// The trust label shown and used for `entry`: its catalog's own label, or
// "community" when the federated-trust policy does not accept it.
std::string effective_trust(const Repo_entry& entry);
}  // namespace marina
