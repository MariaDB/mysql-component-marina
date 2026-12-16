// Copyright (c) 2026 MariaDB Foundation
// Copyright (c) 2026 Frederic Descamps
// SPDX-License-Identifier: GPL-2.0-only

// Ported from mariadb-plugin-marina; server integration uses Host callbacks.
#include <curl/curl.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

#define MAX_CATALOG_BYTES (32U * 1024U * 1024U)
#define MAX_PLUGIN_BYTES (256U * 1024U * 1024U)
#define MAX_SIGNATURE_BYTES (16U * 1024U)
#define MAX_PUBLIC_KEY_BYTES (4U * 1024U)

#include <rapidjson/document.h>
#include <stdexcept>
#include <utility>
#include "marina_core.h"
#include "marina_repositories.h"
#include "tool/marina_tool.h"
namespace marina {
static Host host;
static std::mutex repo_lock;
static std::mutex operation_lock;
static std::vector<Repo_entry> entries;
// The verified body and Minisign signature of every loaded catalog, by
// catalog name: marina_tool follows them to a federated catalog whose key is
// not installed (see tool_write()).
typedef std::map<std::string, std::pair<std::string, std::string>>
    Catalog_proofs;
static Catalog_proofs catalog_proofs;
static char status_message[2048] = "Catalog has not been refreshed";
static unsigned long repo_connect_timeout = 10;
static unsigned long repo_transfer_timeout = 120;
static Repo_conflict_policy conflict_policy = REPO_CONFLICT_NEWEST;
// Federated-trust policy (see set_trust_policy()), the key lines of the
// Minisign keys found in trusted_keys_dir at the last refresh with their key
// file and local trust (see repo_effective_trust()), and the key file
// (MARINA_TOOL_BUILTIN_KEY for the built-in key) and local trust of each
// configured catalog's key.
enum Trust_policy { TRUST_LOCAL_KEYS, TRUST_NONE };
static Trust_policy trust_policy = TRUST_LOCAL_KEYS;
static std::string trusted_keys_dir;
typedef std::map<std::string, std::pair<std::string, int>> Trusted_keys;
static Trusted_keys trusted_keys;
static std::map<std::string, std::string> catalog_keys;
static std::map<std::string, int> catalog_trust;
// Where license keys are looked up (set_license_dir()), and the keys an
// agent task carries (set_license_keys()).
static std::string license_dir;
static std::map<std::string, std::string> license_keys;
// Download tracking (set_download_tracking()): each catalog's tracker from
// its last verified copy, and each loaded catalog's URL, by catalog name.
static bool download_tracking = false;
static std::map<std::string, std::string> catalog_trackers;
static std::map<std::string, std::string> catalog_urls;
#define MAX_TRACKER_URL 2048

static void set_message(const std::string& s) {
  std::lock_guard<std::mutex> guard(repo_lock);
  snprintf(status_message, sizeof(status_message), "%s", s.c_str());
}

struct Download {
  std::string data;
  size_t limit;
  bool too_large;
  Download(size_t n) : limit(n), too_large(false) {}
};

static size_t curl_write(char* ptr, size_t size, size_t nmemb, void* opaque) {
  Download* d = static_cast<Download*>(opaque);
  if (size && nmemb > SIZE_MAX / size) {
    d->too_large = true;
    return 0;
  }
  size_t n = size * nmemb;
  if (n > d->limit - std::min(d->limit, d->data.size())) {
    d->too_large = true;
    return 0;
  }
  try {
    d->data.append(ptr, n);
  } catch (...) {
    return 0;
  }
  return n;
}

static bool https_fetch(const std::string& url, size_t limit, std::string* out,
                        std::string* error,
                        const std::vector<std::string>* headers = nullptr) {
  if (!repo_url_valid(url)) {
    *error = "Only http:// and https:// URLs are allowed";
    return false;
  }
  CURL* curl = curl_easy_init();
  if (!curl) {
    *error = "Cannot initialize libcurl";
    return false;
  }
  Download d(limit);
  char curl_error[CURL_ERROR_SIZE] = {0};
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
#if LIBCURL_VERSION_NUM >= 0x075500 /* 7.85.0 */
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                   (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                   (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, (long)repo_connect_timeout);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)repo_transfer_timeout);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  // HTTP/1.1 and bounded retries tolerate incomplete HTTP/2 TLS shutdowns.
  curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "mysql-marina/0.1");
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &d);
  struct curl_slist* header_list = nullptr;
  if (headers) {
    for (const std::string& header : *headers)
      header_list = curl_slist_append(header_list, header.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
  }
  CURLcode rc = CURLE_OK;
  long response = 0;
  for (int attempt = 0; attempt < 3; ++attempt) {
    d.data.clear();
    d.too_large = false;
    curl_error[0] = 0;
    response = 0;
    rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response);
    bool transient = rc == CURLE_RECV_ERROR || rc == CURLE_PARTIAL_FILE ||
                     rc == CURLE_SSL_CONNECT_ERROR || rc == CURLE_GOT_NOTHING ||
                     rc == CURLE_HTTP2 || response == 429 || response >= 500;
    if (!transient || d.too_large || attempt == 2)
      break;
  }
  curl_easy_cleanup(curl);
  curl_slist_free_all(header_list);
  if (rc != CURLE_OK || response < 200 || response >= 300) {
    if (d.too_large)
      *error = "Download exceeds configured safety limit";
    else if (rc != CURLE_OK)
      *error = curl_error[0] ? curl_error : curl_easy_strerror(rc);
    else
      *error = "HTTP " + std::to_string(response) + " returned for " + url;
    return false;
  }
  out->swap(d.data);
  return true;
}

// Production uses the HTTP(S) transport; core tests supply a deterministic host
// transport.
static bool fetch(const std::string& url, size_t limit, std::string* out,
                  std::string* error,
                  const std::vector<std::string>* headers = nullptr) {
  if (headers && host.sent_headers)
    host.sent_headers(url, *headers);
  return host.download ? host.download(url, limit, out, error)
                       : https_fetch(url, limit, out, error, headers);
}

static bool read_trusted_key(std::string* contents, std::string* error,
                             const char* key_file) {
  if (!key_file || !key_file[0]) {
    *error =
        "Repository trusted_key_file must name a local Minisign public key";
    return false;
  }
  int fd = open(key_file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    *error =
        std::string("Cannot open trusted Minisign key: ") + strerror(errno);
    return false;
  }
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      st.st_size > MAX_PUBLIC_KEY_BYTES) {
    close(fd);
    *error =
        "Trusted Minisign key must be a non-empty regular file under 4 KiB";
    return false;
  }
  if (st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH))) {
    close(fd);
    *error =
        "Trusted Minisign key must be root-owned and not group- or "
        "world-writable";
    return false;
  }
  contents->clear();
  contents->resize((size_t)st.st_size);
  size_t done = 0;
  while (done < contents->size()) {
    ssize_t n = read(fd, &(*contents)[done], contents->size() - done);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0) {
      close(fd);
      *error = "Cannot read the complete trusted Minisign key";
      return false;
    }
    done += (size_t)n;
  }
  close(fd);
  return true;
}

static std::vector<std::string> text_lines(const std::string& text) {
  std::vector<std::string> lines;
  size_t begin = 0;
  while (begin < text.size()) {
    size_t end = text.find('\n', begin);
    if (end == std::string::npos)
      end = text.size();
    std::string line = text.substr(begin, end - begin);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    lines.push_back(line);
    begin = end + 1;
  }
  while (!lines.empty() && lines.back().empty())
    lines.pop_back();
  return lines;
}

static bool decode_base64(const std::string& input, size_t expected,
                          std::vector<unsigned char>* output) {
  if (input.empty() || input.size() % 4)
    return false;
  output->resize(input.size() / 4 * 3);
  int n = EVP_DecodeBlock(output->data(),
                          reinterpret_cast<const unsigned char*>(input.data()),
                          (int)input.size());
  if (n < 0)
    return false;
  if (!input.empty() && input.back() == '=')
    --n;
  if (input.size() > 1 && input[input.size() - 2] == '=')
    --n;
  if ((size_t)n != expected)
    return false;
  output->resize((size_t)n);
  return true;
}

static bool ed25519_verify(const unsigned char public_key[32],
                           const unsigned char signature[64],
                           const unsigned char* message, size_t message_len) {
  EVP_PKEY* key =
      EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, public_key, 32);
  EVP_MD_CTX* ctx = key ? EVP_MD_CTX_new() : NULL;
  bool valid = ctx && EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, key) == 1 &&
               EVP_DigestVerify(ctx, signature, 64, message, message_len) == 1;
  EVP_MD_CTX_free(ctx);
  EVP_PKEY_free(key);
  return valid;
}

static bool verify_minisign(const std::string& message,
                            const std::string& signature_text,
                            const std::string& public_key_text,
                            std::string* error) {
  const std::string trusted_prefix = "trusted comment: ";
  std::vector<std::string> key_lines = text_lines(public_key_text);
  std::vector<std::string> sig_lines = text_lines(signature_text);
  if (key_lines.size() != 2 || sig_lines.size() != 4 ||
      key_lines[0].compare(0, 18, "untrusted comment:") != 0 ||
      sig_lines[0].compare(0, 18, "untrusted comment:") != 0 ||
      sig_lines[2].compare(0, trusted_prefix.size(), trusted_prefix) != 0) {
    *error = "Malformed Minisign public key or signature file";
    return false;
  }
  std::vector<unsigned char> key_packet, sig_packet, global_signature;
  if (!decode_base64(key_lines[1], 42, &key_packet) ||
      !decode_base64(sig_lines[1], 74, &sig_packet) ||
      !decode_base64(sig_lines[3], 64, &global_signature)) {
    *error = "Invalid base64 or packet length in Minisign data";
    return false;
  }
  if (key_packet[0] != 'E' || key_packet[1] != 'd' || sig_packet[0] != 'E' ||
      sig_packet[1] != 'D') {
    *error =
        "Unsupported Minisign algorithm (an ED prehashed signature is "
        "required)";
    return false;
  }
  if (memcmp(&key_packet[2], &sig_packet[2], 8)) {
    *error = "Minisign signature key ID does not match the trusted key";
    return false;
  }
  // Minisign ED signatures authenticate a BLAKE2b-512 digest.
  unsigned char digest[64];
  unsigned int digest_len = 0;
  if (EVP_Digest(message.data(), message.size(), digest, &digest_len,
                 EVP_blake2b512(), NULL) != 1 ||
      digest_len != sizeof(digest) ||
      !ed25519_verify(&key_packet[10], &sig_packet[10], digest,
                      sizeof(digest))) {
    *error = "Catalog Minisign signature is invalid";
    return false;
  }
  // The global signature binds the trusted comment to the message signature.
  std::string trusted_comment = sig_lines[2].substr(trusted_prefix.size());
  std::vector<unsigned char> global_message(64 + trusted_comment.size());
  memcpy(global_message.data(), &sig_packet[10], 64);
  memcpy(global_message.data() + 64, trusted_comment.data(),
         trusted_comment.size());
  if (!ed25519_verify(&key_packet[10], global_signature.data(),
                      global_message.data(), global_message.size())) {
    *error = "Minisign trusted-comment signature is invalid";
    return false;
  }
  return true;
}

// A catalog string: no NUL, no CR, at most 2048 bytes, and on one line
// unless multiline (build_signature: its statement, then the minisign
// signature's lines).
static bool json_string_field(const rapidjson::Value& object, const char* key,
                              std::string* out, bool required,
                              std::string* error, bool multiline = false) {
  auto it = object.FindMember(key);
  if (it == object.MemberEnd() && !required) {
    out->clear();
    return true;
  }
  if (it == object.MemberEnd() || !it->value.IsString()) {
    *error = std::string("Catalog field must be a string: ") + key;
    return false;
  }
  out->assign(it->value.GetString(), it->value.GetStringLength());
  if (out->find('\0') != std::string::npos ||
      (!multiline && out->find('\n') != std::string::npos) ||
      out->find('\r') != std::string::npos || out->size() > 2048) {
    *error = std::string("Invalid or oversized catalog field: ") + key;
    return false;
  }
  return true;
}

static bool safe_name(const std::string& s) {
  if (s.empty() || s.size() > 128)
    return false;
  for (unsigned char c : s)
    if (!(std::isalnum(c) || c == '_' || c == '-'))
      return false;
  return true;
}

static bool safe_soname(const std::string& s) {
  if (s.size() < 4 || s.size() > 128 || s.substr(s.size() - 3) != ".so")
    return false;
  for (unsigned char c : s)
    if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.'))
      return false;
  return s.find("..") == std::string::npos;
}

static bool valid_sha256(const std::string& s) {
  if (s.size() != 64)
    return false;
  return std::all_of(s.begin(), s.end(),
                     [](unsigned char c) { return std::isxdigit(c) != 0; });
}

// The optional "federation" list names other catalogs, read live, and the
// Minisign key each one is verified with.
static bool parse_federation(const rapidjson::Value& root,
                             std::vector<Repo_federation_member>* members,
                             std::string* error) {
  auto list = root.FindMember("federation");
  if (list == root.MemberEnd())
    return true;
  if (!list->value.IsArray() || list->value.Size() > 64) {
    *error = "Catalog federation must be a list of at most 64 catalogs";
    return false;
  }
  for (const auto& obj : list->value.GetArray()) {
    Repo_federation_member member;
    if (!obj.IsObject() ||
        !json_string_field(obj, "name", &member.name, true, error) ||
        !json_string_field(obj, "catalog_url", &member.url, true, error) ||
        !json_string_field(obj, "public_key", &member.key, true, error))
      return false;
    for (const Repo_federation_member& other : *members)
      if (other.name == member.name) {
        *error = "Duplicate federated catalog: " + member.name;
        return false;
      }
    if (!repo_name_valid(member.name) || !repo_url_valid(member.url) ||
        !repo_federation_key_valid(member.key)) {
      *error = "Invalid federated catalog in the federation list";
      return false;
    }
    members->push_back(member);
  }
  return true;
}

static bool parse_catalog(const std::string& json,
                          std::vector<Repo_entry>* parsed, std::string* error,
                          std::vector<Repo_federation_member>* members =
                              nullptr) {
  rapidjson::Document root;
  root.Parse<rapidjson::kParseValidateEncodingFlag>(json.data(), json.size());
  if (root.HasParseError() || !root.IsObject() || !root.HasMember("plugins") ||
      !root["plugins"].IsArray()) {
    *error = "Catalog root must be an object containing a plugins array";
    return false;
  }
  if (members && !parse_federation(root, members, error))
    return false;
  if (root["plugins"].Size() > 32768) {
    *error = "Too many catalog entries";
    return false;
  }
  for (const auto& obj : root["plugins"].GetArray()) {
    if (!obj.IsObject()) {
      *error = "Every plugins item must be an object";
      return false;
    }
    // Ambiguous duplicate JSON fields are rejected, including optional fields.
    for (auto i = obj.MemberBegin(); i != obj.MemberEnd(); ++i)
      for (auto j = obj.MemberBegin(); j != i; ++j)
        if (i->name == j->name) {
          *error = "Duplicate catalog field";
          return false;
        }
    Repo_entry e;
    std::string certification;
    // Shared Marina catalogs also list MariaDB builds, marked by
    // mariadb_version alone. They are skipped before any other validation so
    // a MariaDB-only entry cannot make the whole catalog unusable on MySQL.
    const bool has_mysql_version = obj.HasMember("mysql_version");
    const bool has_mariadb_version = obj.HasMember("mariadb_version");
    std::string mariadb_version;
    if (has_mysql_version &&
        !json_string_field(obj, "mysql_version", &e.mysql_version, true, error))
      return false;
    if (has_mariadb_version &&
        !json_string_field(obj, "mariadb_version", &mariadb_version, true,
                           error))
      return false;
    if (!has_mysql_version && !has_mariadb_version) {
      *error = "Catalog field must be a string: mysql_version";
      return false;
    }
    if (!has_mysql_version)
      continue;
    if (has_mariadb_version && e.mysql_version != mariadb_version) {
      *error = "mysql_version and mariadb_version disagree";
      return false;
    }
    if (!json_string_field(obj, "name", &e.name, true, error) ||
        !json_string_field(obj, "repository", &e.repository, true, error) ||
        !json_string_field(obj, "version", &e.version, true, error) ||
        !json_string_field(obj, "architecture", &e.architecture, true, error) ||
        !json_string_field(obj, "soname", &e.soname, true, error) ||
        !json_string_field(obj, "download_url", &e.download_url, true, error) ||
        !json_string_field(obj, "sha256", &e.sha256, true, error) ||
        !json_string_field(obj, "archive_type", &e.archive_type, false,
                           error) ||
        !json_string_field(obj, "archive_member", &e.archive_member, false,
                           error) ||
        !json_string_field(obj, "plugin_types", &e.plugin_types, false,
                           error) ||
        !json_string_field(obj, "license", &e.license, false, error) ||
        !json_string_field(obj, "maturity", &e.maturity, false, error) ||
        !json_string_field(obj, "description", &e.description, false, error) ||
        !json_string_field(obj, "dependencies", &e.dependencies, false,
                           error) ||
        !json_string_field(obj, "message", &e.message, false, error))
      return false;
    if (!json_string_field(obj, "kind", &e.kind, false, error) ||
        !json_string_field(obj, "plugin_names", &e.plugin_names, false,
                           error) ||
        !json_string_field(obj, "trust", &e.trust, false, error) ||
        !json_string_field(obj, "certification", &certification, false,
                           error) ||
        !json_string_field(obj, "foundry_build", &e.foundry_build, false,
                           error) ||
        !json_string_field(obj, "origin", &e.origin, false, error) ||
        !json_string_field(obj, "origin_url", &e.origin_url, false, error) ||
        !json_string_field(obj, "encryption", &e.encryption, false, error) ||
        !json_string_field(obj, "key_id", &e.key_id, false, error) ||
        !json_string_field(obj, "plain_sha256", &e.plain_sha256, false,
                           error) ||
        !json_string_field(obj, "build_signature", &e.build_signature, false,
                           error, true))
      return false;
    // An unknown cipher is reported when the build is installed.
    if (!e.encryption.empty() &&
        (e.key_id.size() != 16 ||
         e.key_id.find_first_not_of("0123456789abcdef") != std::string::npos ||
         !valid_sha256(e.plain_sha256))) {
      *error = "Invalid key_id or plain_sha256 in encrypted catalog entry " +
               e.name;
      return false;
    }
    std::transform(e.plain_sha256.begin(), e.plain_sha256.end(),
                   e.plain_sha256.begin(), ::tolower);
    // Catalogs that predate "trust" say "certification": certified reads as
    // verified. Anything else, or nothing, is community.
    if (e.trust.empty() && certification == "certified")
      e.trust = "verified";
    if (e.trust != "verified" && e.trust != "screened" &&
        e.trust != "commercial")
      e.trust = "community";
    if (e.kind.empty())
      e.kind = "component";
    if (e.kind != "component" && e.kind != "plugin") {
      *error = "kind must be component or plugin";
      return false;
    }
    if (e.kind == "plugin" && !e.plugin_names.empty()) {
      // Accept "a, b" as well as "a,b", and store the canonical form.
      std::string names;
      size_t begin = 0;
      do {
        size_t end = e.plugin_names.find(',', begin);
        std::string name = e.plugin_names.substr(begin, end - begin);
        const size_t first = name.find_first_not_of(" \t");
        const size_t last = name.find_last_not_of(" \t");
        name = first == std::string::npos
                   ? ""
                   : name.substr(first, last - first + 1);
        if (!safe_name(name)) {
          *error = "Catalog entry " + e.name +
                   ": traditional plugins require comma-separated "
                   "plugin_names, got '" +
                   e.plugin_names + "'";
          return false;
        }
        if (!names.empty())
          names += ',';
        names += name;
        if (end == std::string::npos)
          break;
        begin = end + 1;
      } while (true);
      e.plugin_names = names;
    } else if (e.kind != "plugin" && !e.plugin_names.empty()) {
      *error = "plugin_names is only valid for traditional plugins";
      return false;
    }
    if (e.version.empty() || e.version.size() > 255 ||
        e.mysql_version.empty() || e.architecture.empty() ||
        e.mysql_version.size() > 255 || e.architecture.size() > 64 ||
        e.license.size() > 255 || e.maturity.size() > 255 ||
        e.plugin_types.size() > 1024 || e.archive_member.size() > 1024) {
      *error = "Empty version or architecture";
      return false;
    }
    if (!safe_name(e.name) || !safe_soname(e.soname) ||
        !repo_url_valid(e.repository) || !repo_url_valid(e.download_url) ||
        !valid_sha256(e.sha256) ||
        (!e.archive_type.empty() && e.archive_type != "tar.gz") ||
        ((e.archive_type == "tar.gz") != !e.archive_member.empty())) {
      *error =
          "Unsafe name, soname, URL, or SHA-256 in catalog entry " + e.name;
      return false;
    }
    std::transform(e.sha256.begin(), e.sha256.end(), e.sha256.begin(),
                   ::tolower);
    parsed->push_back(e);
  }
  return true;
}

static bool configured_repositories(std::vector<Marina_repository>* out,
                                    std::string* error) {
  std::map<std::string, Marina_repository> repos;
  for (const auto& path : host.config_files)
    if (!repo_read_cnf(path, &repos, error))
      return false;
  if (repos.empty()) {
    *error = "No named repositories configured; add a [marina:name] section";
    return false;
  }
  for (const auto& pair : repos) {
    const Marina_repository& repo = pair.second;
    if (!repo_url_valid(repo.url) ||
        (repo.key.empty() ? repo_builtin_key().empty() : repo.key[0] != '/')) {
      *error = "Repository '" + repo.name +
               "' requires an http:// or https:// catalog_url and an absolute "
               "trusted_key_file";
      return false;
    }
    out->push_back(repo);
  }
  // Keep configuration order so catalog_conflict=FIRST is meaningful.
  std::stable_sort(out->begin(), out->end(),
                   [](const Marina_repository& a, const Marina_repository& b) {
                     return a.order < b.order;
                   });
  return true;
}

// The local trust of the key file `path`: from its .trust file (see
// repo_trust_file()), root-owned like the key, or verified without one.
static bool key_file_trust(const std::string& path, int* rank,
                           std::string* error) {
  const std::string trust_path = repo_trust_file(path);
  struct stat st;
  if (lstat(trust_path.c_str(), &st) && errno == ENOENT) {
    *rank = 2;
    return true;
  }
  std::string text;
  if (!read_trusted_key(&text, error, trust_path.c_str()))
    return false;
  if (!repo_parse_trust(text, rank)) {
    *error = trust_path + " must contain verified, screened, or community";
    return false;
  }
  return true;
}

// The key lines of the Minisign public keys (*.pub) in trusted_keys_dir, with
// their key file and local trust, and the built-in key at verified. A missing
// directory means none; a key file that is unreadable, or not root-owned like
// trusted_key_file, is skipped with a warning, and so is a key whose .trust
// file is.
static Trusted_keys read_trusted_keys(std::vector<std::string>* warnings) {
  Trusted_keys keys;
  const std::string builtin = repo_builtin_key();
  if (!builtin.empty())
    keys[text_lines(builtin).back()] =
        std::make_pair(std::string(MARINA_TOOL_BUILTIN_KEY), 2);
  std::string dir;
  {
    std::lock_guard<std::mutex> guard(repo_lock);
    dir = trusted_keys_dir;
  }
  if (dir.empty())
    return keys;
  DIR* handle = opendir(dir.c_str());
  if (!handle) {
    if (errno != ENOENT && warnings)
      warnings->push_back("Cannot read trusted_keys_dir " + dir + ": " +
                          strerror(errno));
    return keys;
  }
  std::vector<std::string> files;
  while (struct dirent* item = readdir(handle)) {
    const std::string name = item->d_name;
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".pub") == 0)
      files.push_back(dir + "/" + name);
  }
  closedir(handle);
  std::sort(files.begin(), files.end());
  for (const std::string& file : files) {
    std::string contents, error;
    int rank;
    if (!read_trusted_key(&contents, &error, file.c_str()) ||
        !key_file_trust(file, &rank, &error)) {
      if (warnings)
        warnings->push_back("Trusted key " + file + " skipped: " + error);
      continue;
    }
    for (const std::string& line : text_lines(contents))
      if (repo_federation_key_valid(line))
        keys[line] = std::make_pair(file, rank);
  }
  return keys;
}

static std::string local_architecture();

static std::string local_os() {
#if defined(__linux__)
  return "linux";
#elif defined(__APPLE__)
  return "darwin";
#elif defined(__FreeBSD__)
  return "freebsd";
#else
  return "unknown";
#endif
}

// The server's version without its suffix: 9.7.0 for 9.7.0-debug.
static std::string short_server_version() {
  return host.server_version.substr(0, host.server_version.find('-'));
}

// What a catalog that announces a tracker is told when it is fetched.
static std::vector<std::string> identity_headers() {
  std::vector<std::string> headers;
  if (!host.server_uuid.empty())
    headers.push_back("Marina-Server-Uid: " + host.server_uuid);
  headers.push_back("Marina-Flavor: mysql");
  headers.push_back("Marina-Server-Version: " + short_server_version());
  headers.push_back("Marina-Os: " + local_os());
  headers.push_back("Marina-Arch: " + local_architecture());
  headers.push_back("Marina-Client-Version: " MARINA_COMPONENT_VERSION);
  return headers;
}

// A catalog's download_tracker; "" when it has none or a malformed one.
static std::string catalog_tracker(const std::string& json) {
  rapidjson::Document root;
  root.Parse(json.data(), json.size());
  if (root.HasParseError() || !root.IsObject())
    return std::string();
  auto found = root.FindMember("download_tracker");
  if (found == root.MemberEnd() || !found->value.IsString())
    return std::string();
  std::string tracker(found->value.GetString(), found->value.GetStringLength());
  if (tracker.size() > MAX_TRACKER_URL || !repo_url_valid(tracker))
    return std::string();
  return tracker;
}

static bool refresh_repositories(const std::vector<Marina_repository>& repos,
                                 std::string* error,
                                 std::vector<std::string>* warnings) {
  std::vector<Repo_entry> combined;
  Catalog_proofs proofs;
  std::map<std::string, std::string> trackers, urls, previous_trackers;
  {
    std::lock_guard<std::mutex> guard(repo_lock);
    if (download_tracking)
      previous_trackers = catalog_trackers;
  }
  const std::vector<std::string> identity = identity_headers();
  // A federated catalog is verified with the key its parent's signed
  // catalog lists; a configured one with its local trusted_key_file, or the
  // built-in key without one.
  auto load = [&proofs, &trackers, &urls, &previous_trackers, &identity](
                  const Marina_repository& repo,
                  std::vector<Repo_entry>* parsed,
                  std::vector<Repo_federation_member>* members,
                  std::string* error) {
    std::string body, signature, public_key = repo.public_key;
    if (public_key.empty() && repo.key.empty())
      public_key = repo_builtin_key();
    // Only a catalog that announced a tracker learns who fetches it.
    const bool identify = previous_trackers.count(repo.name) > 0;
    if (!(!public_key.empty() ||
          read_trusted_key(&public_key, error, repo.key.c_str())) ||
        !fetch(repo.url, MAX_CATALOG_BYTES, &body, error,
               identify ? &identity : nullptr) ||
        !fetch(repo.url + ".minisig", MAX_SIGNATURE_BYTES, &signature,
               error) ||
        !verify_minisign(body, signature, public_key, error) ||
        !parse_catalog(body, parsed, error, members))
      return false;
    proofs[repo.name] = std::make_pair(body, signature);
    urls[repo.name] = repo.url;
    const std::string tracker = catalog_tracker(body);
    if (!tracker.empty())
      trackers[repo.name] = tracker;
    // A federated catalog ("parent/name") has its key as "comment\nkey\n".
    if (repo.name.find('/') != std::string::npos) {
      const std::string key = text_lines(repo.public_key).back();
      for (Repo_entry& entry : *parsed)
        entry.signer_key = key;
    }
    return true;
  };
  if (!repo_load_entries(repos, &combined, load, error, snapshot(), warnings))
    return false;
  Trusted_keys keys = read_trusted_keys(warnings);
  // A configured catalog's key is trusted as its .trust file says.
  std::map<std::string, std::string> key_files;
  std::map<std::string, int> levels;
  for (const Marina_repository& repo : repos) {
    std::string trust_error;
    key_files[repo.name] = repo.key.empty() ? MARINA_TOOL_BUILTIN_KEY : repo.key;
    levels[repo.name] = 2;
    if (!repo.key.empty() &&
        !key_file_trust(repo.key, &levels[repo.name], &trust_error)) {
      if (warnings)
        warnings->push_back("Catalog '" + repo.name +
                            "' counts as community: " + trust_error);
      levels[repo.name] = 0;
    }
  }
  // Publish one verified snapshot; failed refreshes preserve the previous view.
  std::lock_guard<std::mutex> guard(repo_lock);
  // A catalog that kept its previous builds keeps their proof too.
  for (const Repo_entry& entry : combined)
    for (size_t slash = 0; slash != std::string::npos;) {
      slash = entry.catalog.find('/', slash + 1);
      const std::string name = entry.catalog.substr(0, slash);
      if (!proofs.count(name) && catalog_proofs.count(name)) {
        proofs[name] = catalog_proofs[name];
        if (catalog_trackers.count(name))
          trackers[name] = catalog_trackers[name];
        if (catalog_urls.count(name))
          urls[name] = catalog_urls[name];
      }
    }
  catalog_proofs.swap(proofs);
  catalog_trackers.swap(trackers);
  catalog_urls.swap(urls);
  entries.swap(combined);
  trusted_keys.swap(keys);
  catalog_keys.swap(key_files);
  catalog_trust.swap(levels);
  return true;
}

static bool refresh(std::string* error, std::vector<std::string>* warnings) {
  std::vector<Marina_repository> repos;
  return configured_repositories(&repos, error) &&
         refresh_repositories(repos, error, warnings);
}

static std::string local_architecture() {
#if defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#elif defined(__aarch64__)
  return "aarch64";
#elif defined(__i386__)
  return "x86";
#else
  return "unknown";
#endif
}

static bool compatible(const Repo_entry& e) {
  std::string version(host.server_version);
  return (e.architecture == "any" || e.architecture == local_architecture()) &&
         (e.mysql_version == "any" ||
          (version.compare(0, e.mysql_version.size(), e.mysql_version) == 0 &&
           (version.size() == e.mysql_version.size() ||
            version[e.mysql_version.size()] == '.' ||
            version[e.mysql_version.size()] == '-')));
}

static std::string sha256_hex(const std::string& data) {
  unsigned char digest[32];
  unsigned int length = 0;
  if (EVP_Digest(data.data(), data.size(), digest, &length, EVP_sha256(),
                 nullptr) != 1 ||
      length != 32)
    throw std::runtime_error("SHA-256 failed");
  static const char hex[] = "0123456789abcdef";
  std::string result(64, '0');
  for (size_t i = 0; i < sizeof(digest); ++i) {
    result[i * 2] = hex[digest[i] >> 4];
    result[i * 2 + 1] = hex[digest[i] & 15];
  }
  return result;
}

// An encrypted build (encryption "aes-256-gcm") downloads as
//   "MARINAE1" | key_id (8) | plain_sha256 (32) | nonce (12) | ciphertext | tag
// with the first 60 bytes authenticated too. A license key is 32 bytes kept
// as 64 hex digits; its key_id is the first 8 bytes of its SHA-256, in hex.
static const char encrypted_magic[] = "MARINAE1";
static const size_t encrypted_header = 60, encrypted_tag = 16;

static std::string hex_string(const std::string& bytes) {
  static const char hex[] = "0123456789abcdef";
  std::string result;
  for (unsigned char c : bytes) {
    result += hex[c >> 4];
    result += hex[c & 15];
  }
  return result;
}

static std::string license_key_id(const std::string& key) {
  return sha256_hex(key).substr(0, 16);
}

// Reads a license key file: root-owned, like trusted_key_file, and closed to
// other users since it is a secret.
static bool read_license_key(const std::string& path, std::string* key,
                             std::string* error) {
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    *error = "Cannot open license key " + path + ": " + strerror(errno);
    return false;
  }
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      st.st_size > 4096) {
    close(fd);
    *error = "License key " + path + " must be a regular file under 4 KiB";
    return false;
  }
  if (st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IRWXO))) {
    close(fd);
    *error = "License key " + path +
             " must be root-owned and closed to other users (mode 0640 or "
             "stricter)";
    return false;
  }
  char buffer[4096];
  ssize_t n;
  do
    n = read(fd, buffer, sizeof(buffer));
  while (n < 0 && errno == EINTR);
  close(fd);
  std::string text = repo_trim(std::string(buffer, n > 0 ? (size_t)n : 0));
  OPENSSL_cleanse(buffer, sizeof(buffer));
  bool valid = text.size() == 64 &&
               text.find_first_not_of("0123456789abcdefABCDEF") ==
                   std::string::npos;
  key->assign(32, '\0');
  for (size_t i = 0; valid && i < 32; ++i)
    (*key)[i] = (char)std::stoi(text.substr(i * 2, 2), nullptr, 16);
  OPENSSL_cleanse(&text[0], text.size());
  if (!valid) {
    *error = "License key " + path + " must hold 64 hexadecimal digits";
    return false;
  }
  return true;
}

// The license key `e` needs: one an agent task carries, the catalog's
// license_key_file, or "<key_id>.key" in license_dir.
static bool license_key_for(const Repo_entry& e, std::string* key,
                            std::string* error) {
  std::string dir;
  {
    std::lock_guard<std::mutex> guard(repo_lock);
    auto held = license_keys.find(e.key_id);
    if (held != license_keys.end()) {
      *key = held->second;
      return true;
    }
    dir = license_dir;
  }
  std::string other;
  std::vector<Marina_repository> repos;
  std::string ignored;
  if (configured_repositories(&repos, &ignored))
    for (const Marina_repository& repo : repos)
      if (repo.name == e.catalog && !repo.license_key.empty()) {
        if (!read_license_key(repo.license_key, key, error))
          return false;
        if (license_key_id(*key) == e.key_id)
          return true;
        other = "; license_key_file " + repo.license_key + " holds key " +
                license_key_id(*key);
      }
  if (!dir.empty()) {
    const std::string path = dir + "/" + e.key_id + ".key";
    struct stat st;
    if (!lstat(path.c_str(), &st)) {
      if (!read_license_key(path, key, error))
        return false;
      if (license_key_id(*key) == e.key_id)
        return true;
      other = "; " + path + " holds key " + license_key_id(*key);
    }
  }
  OPENSSL_cleanse(&(*key)[0], key->size());
  // A federated catalog has no [marina:...] section: only the directory.
  const std::string file =
      (dir.empty() ? "license_dir" : dir) + "/" + e.key_id + ".key";
  *error = "License key " + e.key_id + " of '" + e.name + "' is not present: " +
           (e.catalog.find('/') == std::string::npos
                ? "set license_key_file in [marina:" + e.catalog + "] or add " +
                      file
                : "add " + file) +
           other;
  return false;
}

// Replaces an encrypted download with the plugin it holds, after checking
// the license key, the GCM tag, and plain_sha256.
static bool decrypt_download(const Repo_entry& e, std::string* data,
                             std::string* error) {
  if (e.encryption.empty())
    return true;
  if (e.encryption != "aes-256-gcm") {
    *error = "'" + e.name + "' is encrypted with " + e.encryption +
             ", which this Marina version does not support";
    return false;
  }
  if (data->size() < encrypted_header + encrypted_tag ||
      data->compare(0, 8, encrypted_magic) != 0 ||
      hex_string(data->substr(8, 8)) != e.key_id) {
    *error = "The download of '" + e.name +
             "' is not encrypted for license key " + e.key_id;
    return false;
  }
  std::string key;
  if (!license_key_for(e, &key, error))
    return false;
  const unsigned char* in = reinterpret_cast<const unsigned char*>(data->data());
  const size_t length = data->size() - encrypted_header - encrypted_tag;
  std::string plain(length, '\0');
  unsigned char* out = reinterpret_cast<unsigned char*>(&plain[0]);
  int n = 0;
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  bool ok =
      ctx &&
      EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) ==
          1 &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1 &&
      EVP_DecryptInit_ex(ctx, nullptr, nullptr,
                         reinterpret_cast<const unsigned char*>(key.data()),
                         in + 48) == 1 &&
      EVP_DecryptUpdate(ctx, nullptr, &n, in, (int)encrypted_header) == 1 &&
      (length == 0 || EVP_DecryptUpdate(ctx, out, &n, in + encrypted_header,
                                        (int)length) == 1) &&
      EVP_CIPHER_CTX_ctrl(
          ctx, EVP_CTRL_GCM_SET_TAG, (int)encrypted_tag,
          const_cast<unsigned char*>(in + encrypted_header + length)) == 1 &&
      EVP_DecryptFinal_ex(ctx, out + n, &n) == 1;
  EVP_CIPHER_CTX_free(ctx);
  OPENSSL_cleanse(&key[0], key.size());
  if (!ok) {
    *error = "Cannot decrypt '" + e.name +
             "': the license key does not fit or the file was modified";
    return false;
  }
  if (sha256_hex(plain) != e.plain_sha256) {
    *error = "Decrypted file does not match plain_sha256";
    return false;
  }
  data->swap(plain);
  return true;
}

// For a federated catalog whose key is not installed: the key of the catalog
// at the top of e's and the catalogs from it down to e's parent, which
// marina_tool follows when that key's .trust file says "federated
// community". repo_lock must be held.
static void follow_federation(const Repo_entry& e, Marina_tool_build* build) {
  auto top = catalog_keys.find(e.catalog.substr(0, e.catalog.find('/')));
  if (top == catalog_keys.end())
    return;
  for (size_t slash = e.catalog.find('/'); slash != std::string::npos;
       slash = e.catalog.find('/', slash + 1)) {
    auto proof = catalog_proofs.find(e.catalog.substr(0, slash));
    if (proof == catalog_proofs.end()) {
      build->via.clear();
      return;
    }
    build->via.push_back(proof->second);
  }
  build->key = top->second;
}

// Asks marina_tool (see tool/marina_tool.h) to install `payload`, the
// download of `e`, decrypted when it was encrypted: action "install" or
// "update". The tool verifies e's build_signature itself, with the key of
// e's catalog; `warnings` gets what it reports beyond success.
static bool tool_write(const char* action, const Repo_entry& e,
                       const std::string& payload, std::string* warnings,
                       std::string* error) {
  Marina_tool_build build;
  build.catalog = e.catalog;
  build.signature = e.build_signature;
  // Tests inject entries without signed catalogs: a stand-in tool reads the
  // statement alone.
  if (build.signature.empty() && host.tool)
    build.signature = MARINA_TOOL_STATEMENT " name=" + e.name +
                      " version=" + e.version + " soname=" + e.soname +
                      " sha256=" + e.sha256 + " trust=" + e.trust + "\n";
  if (build.signature.empty()) {
    *error = "Catalog '" + e.catalog + "' gives no build_signature for " +
             e.name + " " + e.version +
             ": its Marina Server must publish the catalog again";
    return false;
  }
  {
    std::lock_guard<std::mutex> guard(repo_lock);
    if (e.signer_key.empty()) {
      auto key = catalog_keys.find(e.catalog);
      if (key != catalog_keys.end())
        build.key = key->second;
    } else {
      auto key = trusted_keys.find(e.signer_key);
      if (key != trusted_keys.end())
        build.key = key->second.first;
      else
        follow_federation(e, &build);
    }
    if (build.key.empty() && host.tool)
      build.key = MARINA_TOOL_BUILTIN_KEY;
    if (build.key.empty()) {
      *error =
          "marina_tool installs only builds signed with a key installed "
          "here: add the key of catalog '" +
          e.catalog + "' to " +
          (trusted_keys_dir.empty() ? std::string("marina.trusted_keys_dir")
                                    : trusted_keys_dir);
      return false;
    }
  }
  std::string message;
  if (!marina_tool_write(host.plugin_dir, action, build, payload, &message,
                         error, host.tool))
    return false;
  *warnings = marina_tool_warnings(message);
  return true;
}

// marina_tool's "restore", "commit", and "uninstall" actions.
static bool tool_file_action(const char* action, const std::string& soname,
                             std::string* error,
                             std::string* warnings = nullptr) {
  std::string message;
  if (!marina_tool_file_action(host.plugin_dir, action, soname, false,
                               &message, error, host.tool))
    return false;
  if (warnings)
    *warnings = marina_tool_warnings(message);
  return true;
}

static bool sql_soname(const char* command, const Repo_entry& entry,
                       std::string* error) {
  return host.load(command, entry, error);
}

static bool marina_module(const std::string& soname) {
  return soname == "marina.so" || soname == "marina_agent.so" ||
         soname == "component_marina.so" ||
         soname == "component_marina_agent.so";
}

// The trust of `e` here: its label, as far as the local trust of the key
// that signed its catalog goes (see repo_effective_trust()). That is the
// .trust file of a configured catalog's trusted_key_file for its own builds
// (verified without one); for a federated
// catalog's, the trust of its key in trusted_keys_dir under the
// federated-trust policy, and community when the key is not there.
// marina_tool works it out again before writing a build. repo_lock must be
// held.
static std::string trust_of(const Repo_entry& e) {
  if (e.signer_key.empty()) {
    auto level = catalog_trust.find(e.catalog.substr(0, e.catalog.find('/')));
    return repo_effective_trust(
        e.trust, level == catalog_trust.end() ? 2 : level->second);
  }
  auto key = trusted_keys.find(e.signer_key);
  return repo_effective_trust(
      e.trust, trust_policy == TRUST_NONE || key == trusted_keys.end()
                   ? 0
                   : key->second.second);
}

static int trust_rank(const std::string& trust) {
  return repo_trust_rank(trust);
}

// The lowest trust a request accepts, from the label that ends its version
// ("1.2@community", or "community" alone): 2 verified, 1 screened, 0 any.
// Without a label, verified and commercial builds; "@certified" is the
// older spelling of "@verified". `version` keeps only the version.
static int requested_trust(std::string* version, bool* labelled) {
  size_t at = version->rfind('@');
  std::string label = at == std::string::npos ? *version : version->substr(at + 1);
  int required = label == "verified" || label == "certified" ? 2
                 : label == "screened"                        ? 1
                 : label == "community"                       ? 0
                                                              : -1;
  *labelled = required >= 0;
  if (!*labelled)
    return 2;
  version->erase(at == std::string::npos ? 0 : at);
  return required;
}

// Selects the build to install: the newest compatible one, or `version`, at
// the trust its label asks for. The trust is the effective one (trust_of()).
static bool catalog_entry(const std::string& name, Repo_entry* selected,
                          std::string* error, const std::string& catalog,
                          const std::string& requested) {
  std::lock_guard<std::mutex> guard(repo_lock);
  std::string version = requested;
  bool labelled;
  const int required = requested_trust(&version, &labelled);
  const std::string label = required == 2 ? "verified" : "screened or verified";
  const Repo_entry* entry;
  std::vector<Repo_entry> trusted;  // entry may point into it
  if (version.empty() && required) {
    bool known = false;
    for (const Repo_entry& e : entries) {
      known = known || e.name == name;
      if (e.name == name && (trust_rank(trust_of(e)) >= required ||
                             (!labelled && e.trust == "commercial")))
        trusted.push_back(e);
    }
    if (!known)
      return repo_select_entry(entries, name, catalog, compatible, error,
                               conflict_policy) != NULL;
    entry = trusted.empty() ? NULL
                            : repo_select_entry(trusted, name, catalog,
                                                compatible, error,
                                                conflict_policy);
    if (trusted.empty())
      *error = "No build of '" + name + "' is " + label;
    else if (!entry && error->rfind("No compatible catalog entry", 0) == 0)
      *error = "No compatible " + label + " build of '" + name + "'" +
               (catalog.empty() ? std::string()
                                : " in catalog '" + catalog + "'");
    if (!entry && !labelled)
      *error += ": add @community to the name to accept any label";
  } else {
    entry = repo_select_entry(entries, name, catalog, compatible, error,
                              conflict_policy, version);
    if (entry && required && trust_rank(trust_of(*entry)) < required &&
        (labelled || entry->trust != "commercial")) {
      *error = "'" + name + "' " + version + " is " + trust_of(*entry) +
               ", not " + label +
               (labelled ? std::string()
                         : ": use '" + name + "@" + version +
                               "@community' to install it");
      return false;
    }
  }
  if (!entry)
    return false;
  // A commercial build installs only where its catalog's key is present:
  // configured locally, or in trusted_keys_dir for a federated catalog.
  if (entry->trust == "commercial" && !entry->signer_key.empty() &&
      !trusted_keys.count(entry->signer_key)) {
    *error = "'" + name + "' is commercial: the public key of catalog '" +
             entry->catalog + "' is not present in " +
             (trusted_keys_dir.empty() ? std::string("trusted_keys_dir")
                                       : trusted_keys_dir);
    return false;
  }
  *selected = *entry;
  if (marina_module(entry->soname)) {
    *error = "Marina cannot manage itself or the other Marina module";
    return false;
  }
  return true;
}

static std::string metadata_path(const std::string& soname) {
  return host.plugin_dir + "/" + soname + ".marina.meta";
}

static bool read_installed_version(const std::string& soname,
                                   std::string* version,
                                   std::string* sha256 = NULL) {
  int fd =
      open(metadata_path(soname).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return false;
  char data[512];
  ssize_t length = read(fd, data, sizeof(data));
  close(fd);
  if (length <= 0 || length == (ssize_t)sizeof(data))
    return false;
  const char* newline = static_cast<const char*>(memchr(data, '\n', length));
  size_t version_length = newline ? (size_t)(newline - data) : (size_t)length;
  if (!version_length || version_length > 255)
    return false;
  version->assign(data, version_length);
  if (sha256) {
    sha256->clear();
    if (newline) {
      const char* start = newline + 1;
      const char* end =
          static_cast<const char*>(memchr(start, '\n', data + length - start));
      if (end && end - start == 64)
        sha256->assign(start, 64);
    }
  }
  return true;
}

static bool loaded_version(const std::string& soname, std::string* version) {
  Runtime_info info = host.runtime(soname);
  *version = info.version;
  return info.loaded;
}

// The catalog recorded at install time, or empty for unmanaged libraries.
static std::string installed_catalog(const std::string& soname) {
  std::string version, checksum;
  if (!read_installed_version(soname, &version, &checksum) ||
      !valid_sha256(checksum))
    return "";
  std::ifstream file(metadata_path(soname));
  std::string line, catalog;
  std::getline(file, line);
  std::getline(file, line);
  std::getline(file, catalog);
  return catalog;
}

static bool managed(const Repo_entry& entry, std::string* error) {
  std::string catalog = installed_catalog(entry.soname);
  if (catalog.empty()) {
    *error =
        "Refusing to modify an unmanaged library (verified metadata is "
        "missing)";
    return false;
  }
  if (catalog != entry.catalog) {
    *error = "Installed library belongs to another catalog: " + catalog;
    return false;
  }
  return true;
}

// Whether a build of the catalog plugin `name` is loaded, and its version:
// the one Marina recorded when it installed it, else the loaded library's.
static bool catalog_plugin_loaded(const std::string& name,
                                  std::string* version) {
  std::vector<std::string> sonames;
  {
    std::lock_guard<std::mutex> guard(repo_lock);
    for (const Repo_entry& e : entries)
      if (e.name == name &&
          std::find(sonames.begin(), sonames.end(), e.soname) == sonames.end())
        sonames.push_back(e.soname);
  }
  for (const std::string& soname : sonames)
    if (loaded_version(soname, version)) {
      std::string installed;
      if (read_installed_version(soname, &installed))
        *version = installed;
      return true;
    }
  return false;
}

// Refuses to install or update `entry` while a catalog plugin its
// dependencies name is not loaded, or is loaded in a version that doesn't
// meet a constraint ("profiler>0.1.0"). A name no catalog has, such as a
// component the server ships, is not checked.
static bool require_dependencies(const Repo_entry& entry, std::string* error) {
  std::string invalid = repo_invalid_dependency(entry.dependencies);
  if (!invalid.empty()) {
    *error = entry.name + " has an invalid dependency \"" + invalid +
             "\": its catalog must correct it before it can be installed";
    return false;
  }
  std::vector<Repo_dependency> dependencies =
      repo_dependencies(entry.dependencies, entry.name);
  std::vector<std::string> names, problems;
  std::string missing, missing_names;
  size_t count = 0;
  for (const Repo_dependency& dependency : dependencies)
    if (std::find(names.begin(), names.end(), dependency.name) == names.end())
      names.push_back(dependency.name);
  for (const std::string& name : names) {
    bool listed = false;
    {
      std::lock_guard<std::mutex> guard(repo_lock);
      for (const Repo_entry& e : entries)
        listed = listed || e.name == name;
    }
    if (!listed)
      continue;
    std::string text, version;
    bool matches = true;
    for (const Repo_dependency& dependency : dependencies)
      if (dependency.name == name)
        text += (text.empty() ? "" : ", ") + repo_dependency_text(dependency);
    bool loaded = catalog_plugin_loaded(name, &version);
    for (const Repo_dependency& dependency : dependencies)
      if (dependency.name == name)
        matches = matches && repo_dependency_matches(dependency, version);
    if (!loaded) {
      missing += (missing.empty() ? "" : ", ") + text;
      missing_names += (missing_names.empty() ? "" : ", ") + name;
      ++count;
    } else if (!matches) {
      problems.push_back(entry.name + " requires " + text + ", but " + name +
                         " " + version + " is installed: update " + name +
                         " first");
    }
  }
  if (!missing.empty())
    problems.insert(problems.begin(),
                    entry.name + " requires " + missing + ", which " +
                        (count == 1 ? "is" : "are") +
                        " not installed: install " + missing_names + " first");
  if (problems.empty())
    return true;
  *error = problems[0];
  for (size_t i = 1; i < problems.size(); ++i)
    *error += "; " + problems[i];
  return false;
}

// Refuses to uninstall `name` while a loaded catalog plugin requires it.
static bool require_no_dependents(const std::string& name, std::string* error) {
  std::vector<std::string> dependents;
  {
    std::lock_guard<std::mutex> guard(repo_lock);
    for (const Repo_entry& e : entries)
      for (const Repo_dependency& dependency :
           repo_dependencies(e.dependencies, e.name))
        if (dependency.name == name &&
            std::find(dependents.begin(), dependents.end(), e.name) ==
                dependents.end())
          dependents.push_back(e.name);
  }
  std::string version;
  for (const std::string& dependent : dependents)
    if (catalog_plugin_loaded(dependent, &version)) {
      *error = dependent + " requires " + name + ": uninstall " + dependent +
               " first";
      return false;
    }
  return true;
}

// Download reports go to a thread of their own once start_reporter() ran,
// so that an install never waits for a tracker: at most 64 wait, later ones
// are dropped, and the ones still waiting when the component stops are
// dropped too.
struct Download_report {
  std::string tracker, body, what;
};
static std::mutex reporter_lock;
static std::condition_variable reporter_wake;
static std::vector<Download_report> reports;
static bool reporter_running = false, reporter_stop = false;
static std::thread reporter;
static const size_t MAX_WAITING_REPORTS = 64;

static std::string json_quote(const std::string& s) {
  std::string out = "\"";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += (char)c;
    } else if (c < 0x20) {
      char escaped[8];
      snprintf(escaped, sizeof(escaped), "\\u%04x", c);
      out += escaped;
    } else {
      out += (char)c;
    }
  }
  return out + "\"";
}

// Posts a report: 2 s to connect, 5 s in all, no redirect, no retry.
static bool post_report(const Download_report& report, std::string* error) {
  if (host.report)
    return host.report(report.tracker, report.body, error);
  CURL* curl = curl_easy_init();
  if (!curl) {
    *error = "Cannot initialize libcurl";
    return false;
  }
  char curl_error[CURL_ERROR_SIZE] = {0};
  struct curl_slist* headers =
      curl_slist_append(nullptr, "Content-Type: application/json");
  Download sink(4096);
  curl_easy_setopt(curl, CURLOPT_URL, report.tracker.c_str());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, report.body.c_str());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)report.body.size());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
#if LIBCURL_VERSION_NUM >= 0x075500 /* 7.85.0 */
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                   (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 2L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
  curl_easy_setopt(curl, CURLOPT_USERAGENT,
                   "mysql-marina/" MARINA_COMPONENT_VERSION);
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
  CURLcode rc = curl_easy_perform(curl);
  long response = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response);
  curl_easy_cleanup(curl);
  curl_slist_free_all(headers);
  if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && sink.too_large)) {
    *error = curl_error[0] ? curl_error : curl_easy_strerror(rc);
    return false;
  }
  if (response < 200 || response >= 300) {
    *error = "HTTP " + std::to_string(response);
    return false;
  }
  return true;
}

static void send_report(const Download_report& report) {
  std::string error;
  if (!post_report(report, &error) && host.warning)
    host.warning("Marina: could not report the " + report.what + " to " +
                 report.tracker + ": " + error);
}

static void reporter_loop() {
  std::unique_lock<std::mutex> lock(reporter_lock);
  while (!reporter_stop) {
    if (reports.empty()) {
      reporter_wake.wait(lock);
      continue;
    }
    Download_report report = reports.front();
    reports.erase(reports.begin());
    lock.unlock();
    send_report(report);
    lock.lock();
  }
  reports.clear();
}

// Reports an install or update of a build to its catalog's tracker, when
// the catalog announces one and download tracking is on.
static void report_download(const char* operation, const Repo_entry& e,
                            const std::string& previous_version) {
  std::string tracker, catalog_url;
  {
    std::lock_guard<std::mutex> guard(repo_lock);
    auto found = catalog_trackers.find(e.catalog);
    if (!download_tracking || found == catalog_trackers.end())
      return;
    tracker = found->second;
    catalog_url = catalog_urls[e.catalog];
  }
  std::string body = "{\"schema_version\":1,\"operation\":" +
                     json_quote(operation) +
                     ",\"catalog_url\":" + json_quote(catalog_url) +
                     ",\"name\":" + json_quote(e.name) +
                     ",\"version\":" + json_quote(e.version);
  if (!previous_version.empty())
    body += ",\"previous_version\":" + json_quote(previous_version);
  body += ",\"soname\":" + json_quote(e.soname) +
          ",\"sha256\":" + json_quote(e.sha256) +
          ",\"server_uid\":" + json_quote(host.server_uuid) +
          ",\"flavor\":\"mysql\",\"server_version\":" +
          json_quote(short_server_version()) +
          ",\"os\":" + json_quote(local_os()) +
          ",\"architecture\":" + json_quote(local_architecture()) +
          ",\"client_version\":\"" MARINA_COMPONENT_VERSION "\"}";
  Download_report report{tracker, body,
                         std::string(operation) + " of " + e.name + " " +
                             e.version};
  {
    std::lock_guard<std::mutex> guard(reporter_lock);
    if (reporter_running) {
      if (reports.size() < MAX_WAITING_REPORTS) {
        reports.push_back(report);
        reporter_wake.notify_all();
      }
      return;
    }
  }
  send_report(report);
}

static bool install(const std::string& name, std::string* error,
                    std::string* notice, const std::string& catalog,
                    const std::string& version) {
  std::lock_guard<std::mutex> operation_guard(operation_lock);
  Repo_entry selected;
  if (!catalog_entry(name, &selected, error, catalog, version) ||
      !require_dependencies(selected, error))
    return false;

  std::string path = host.plugin_dir + "/" + selected.soname;
  struct stat st;
  if (!lstat(path.c_str(), &st)) {
    if (!S_ISREG(st.st_mode)) {
      *error =
          "Plugin path already exists but does not resolve to a regular "
          "file: " +
          path;
      return false;
    }
    std::string installed_version, runtime_version, installed_sha256;
    bool is_loaded = loaded_version(selected.soname, &runtime_version);
    bool trusted = read_installed_version(selected.soname, &installed_version,
                                          &installed_sha256);
    bool owned = trusted && managed(selected, error);
    if (owned && (installed_version != selected.version ||
                  installed_sha256 != selected.sha256)) {
      *error = selected.name + " " + installed_version +
               " is already installed; use marina_update to install " +
               selected.version;
      return false;
    }
    if (owned) {
      if (is_loaded) {
        *notice = selected.name + " " + installed_version +
                  " is already installed and loaded";
        return true;
      }
      if (!sql_soname("INSTALL", selected, error))
        return false;
      *notice =
          "Loaded already-installed " + selected.name + " " + installed_version;
      return true;
    }
    *error =
        "Plugin path already exists without matching trusted repository "
        "metadata: " +
        path +
        ". Remove or relocate it before repository installation, or load "
        "the unmanaged file with INSTALL COMPONENT or INSTALL PLUGIN manually";
    return false;
  }
  if (errno != ENOENT) {
    *error = "Cannot inspect plugin path: " + std::string(strerror(errno));
    return false;
  }

  std::string data;
  if (!fetch(selected.download_url, MAX_PLUGIN_BYTES, &data, error))
    return false;
  if (sha256_hex(data) != selected.sha256) {
    *error = "SHA-256 mismatch; downloaded file was not installed";
    return false;
  }
  if (!decrypt_download(selected, &data, error))
    return false;
  std::string warnings;
  if (!tool_write("install", selected, data, &warnings, error))
    return false;
  if (!sql_soname("INSTALL", selected, error)) {
    /* The library and its metadata are still unreferenced when the loader
       rejects them. Remove both so a later retry cannot mistake them for a
       verified installation. */
    std::string ignored;
    tool_file_action("uninstall", selected.soname, &ignored);
    return false;
  }
  *notice = "Installed and loaded " + selected.name + " " + selected.version;
  report_download("install", selected, std::string());
  if (!warnings.empty())
    *notice += ". " + warnings;
  if (!selected.dependencies.empty())
    *notice += ". Dependencies: " + selected.dependencies;
  if (!selected.message.empty())
    *notice += ". " + selected.message;
  return true;
}

// Uninstall acts on what is on disk: any catalog naming the plugin supplies
// its soname, and catalog_conflict does not apply. The entry from the catalog
// recorded at install time is preferred so the loader sees the original kind
// and plugin names. A catalog argument only restricts removal to a library
// installed from that catalog.
static bool uninstall(const std::string& name, std::string* error,
                      std::string* notice, const std::string& catalog = "") {
  std::lock_guard<std::mutex> operation_guard(operation_lock);
  if (!require_no_dependents(name, error))
    return false;
  std::vector<Repo_entry> matches;
  {
    std::lock_guard<std::mutex> guard(repo_lock);
    for (const Repo_entry& e : entries)
      if (e.name == name)
        matches.push_back(e);
  }
  if (matches.empty()) {
    *error = "No catalog entry named '" + name + "'";
    return false;
  }
  std::string within;
  {
    std::lock_guard<std::mutex> guard(repo_lock);
    if (!repo_resolve_catalog(entries, catalog, &within, error))
      return false;
  }
  Repo_entry selected;
  bool found = false;
  for (const Repo_entry& e : matches) {
    if (marina_module(e.soname)) {
      *error = "Marina cannot manage itself or the other Marina module";
      return false;
    }
    std::string recorded = installed_catalog(e.soname);
    if (recorded.empty() ||
        (!within.empty() && recorded != within))
      continue;
    if (found && selected.soname != e.soname) {
      *error = "Plugin '" + name + "' matches several installed libraries (" +
               selected.soname + ", " + e.soname + "); remove one manually";
      return false;
    }
    if (!found || e.catalog == recorded)
      selected = e;
    found = true;
  }
  if (!found) {
    *error = "Plugin '" + name + "' is not installed by Marina" +
             (catalog.empty() ? std::string()
                              : " from catalog '" + catalog + "'");
    return false;
  }
  struct stat st;
  if (lstat((host.plugin_dir + "/" + selected.soname).c_str(), &st) ||
      !S_ISREG(st.st_mode)) {
    *error = "Installed library is missing or is not a regular file";
    return false;
  }
  std::string ignored_version;
  if (loaded_version(selected.soname, &ignored_version) &&
      !sql_soname("UNINSTALL", selected, error))
    return false;
  std::string warnings;
  if (!tool_file_action("uninstall", selected.soname, error, &warnings)) {
    *error = "Plugin unloaded but not removed: " + *error;
    return false;
  }
  *notice = "Removed " + selected.name + " (" + selected.soname + ")";
  if (!warnings.empty())
    *notice += ". " + warnings;
  return true;
}

// The catalog a plugin was installed from, or empty when Marina did not
// install it.
static std::string installed_from(const std::string& name) {
  std::vector<std::string> sonames;
  {
    std::lock_guard<std::mutex> guard(repo_lock);
    for (const Repo_entry& e : entries)
      if (e.name == name &&
          std::find(sonames.begin(), sonames.end(), e.soname) == sonames.end())
        sonames.push_back(e.soname);
  }
  for (const std::string& soname : sonames) {
    std::string recorded = installed_catalog(soname);
    if (!recorded.empty())
      return recorded;
  }
  return "";
}

// With an explicit version, update also installs an older build. Without a
// catalog, it stays in the catalog the plugin was installed from.
static bool update(const std::string& name, std::string* error,
                   std::string* notice, const std::string& requested_catalog,
                   const std::string& version) {
  std::lock_guard<std::mutex> operation_guard(operation_lock);
  std::string catalog = requested_catalog;
  if (catalog.empty())
    catalog = installed_from(name);
  Repo_entry selected;
  if (!catalog_entry(name, &selected, error, catalog, version) ||
      !require_dependencies(selected, error))
    return false;
  if (!managed(selected, error))
    return false;

  std::string final_path = host.plugin_dir + "/" + selected.soname;
  std::string backup_path = final_path + ".marina.backup";
  struct stat st;
  if (lstat(final_path.c_str(), &st) || !S_ISREG(st.st_mode)) {
    *error = "Installed plugin file is missing or is not a regular file";
    return false;
  }
  std::string installed_version, installed_sha256;
  std::string runtime_version;
  auto previous = host.runtime(selected.soname);
  bool was_loaded = previous.loaded;
  runtime_version = previous.version;
  Repo_entry restore_entry = selected;
  if (!previous.plugin_names.empty()) {
    restore_entry.plugin_names.clear();
    for (const auto& name : previous.plugin_names) {
      if (!restore_entry.plugin_names.empty())
        restore_entry.plugin_names += ',';
      restore_entry.plugin_names += name;
    }
  }
  read_installed_version(selected.soname, &installed_version,
                         &installed_sha256);
  if (installed_version.empty())
    installed_version = runtime_version;
  if (installed_version == selected.version &&
      installed_sha256 == selected.sha256) {
    *notice = selected.name + " " + selected.version +
              " is already installed; no download or update was needed";
    return true;
  }

  /* Fetch and authenticate the replacement while the old plugin is live. */
  std::string data;
  if (!fetch(selected.download_url, MAX_PLUGIN_BYTES, &data, error))
    return false;
  if (sha256_hex(data) != selected.sha256) {
    *error = "SHA-256 mismatch; the installed plugin was not changed";
    return false;
  }
  if (!decrypt_download(selected, &data, error))
    return false;

  if (!lstat(backup_path.c_str(), &st) || errno != ENOENT) {
    *error = "A previous update backup exists; manual recovery is required";
    return false;
  }
  if (was_loaded && !sql_soname("UNINSTALL", selected, error))
    return false;
  // The tool keeps the current files as a backup until commit.
  std::string install_error, warnings;
  if (!tool_write("update", selected, data, &warnings, &install_error)) {
    std::string reload_error;
    bool reloaded =
        !was_loaded || sql_soname("INSTALL", restore_entry, &reload_error);
    *error = "Update failed: " + install_error +
             (reloaded ? std::string(". The previous version is unchanged")
                       : ". WARNING: the previous version could not be "
                         "loaded again: " +
                             reload_error);
    return false;
  }
  if (was_loaded && !sql_soname("INSTALL", selected, &install_error)) {
    // A failed multi-plugin load can leave a plugin live if its own deinit
    // fails. Never replace a library still in use. Keep the backup for
    // manual recovery.
    if (host.runtime(selected.soname).loaded &&
        !sql_soname("UNINSTALL", selected, error)) {
      *error = "Update failed: " + install_error +
               ". New library could not be unloaded; backup retained. " +
               *error;
      return false;
    }
    std::string reload_error;
    bool reloaded =
        tool_file_action("restore", selected.soname, &reload_error) &&
        sql_soname("INSTALL", restore_entry, &reload_error);
    *error = "Update failed: " + install_error;
    *error +=
        reloaded
            ? ". Previous version restored and loaded"
            : ". WARNING: previous version could not be restored and loaded: " +
                  reload_error;
    return false;
  }
  if (!tool_file_action("commit", selected.soname, error)) {
    *error = "Plugin updated, but its backup could not be removed: " + *error;
    return false;
  }
  *notice = "Updated " + selected.name + " to " + selected.version;
  report_download("update", selected, installed_version);
  *notice += was_loaded ? " and loaded it" : " (it remains unloaded)";
  if (!warnings.empty())
    *notice += ". " + warnings;
  if (!selected.dependencies.empty())
    *notice += ". Dependencies: " + selected.dependencies;
  if (!selected.message.empty())
    *notice += ". " + selected.message;
  return true;
}

void configure(Host value) {
  host = std::move(value);
}
void set_conflict_policy(unsigned long policy) {
  std::lock_guard<std::mutex> lock(repo_lock);
  conflict_policy = static_cast<Repo_conflict_policy>(policy);
}
void set_trust_policy(unsigned long policy) {
  std::lock_guard<std::mutex> lock(repo_lock);
  trust_policy = static_cast<Trust_policy>(policy);
}
void set_trusted_keys_dir(const std::string& dir) {
  std::lock_guard<std::mutex> lock(repo_lock);
  trusted_keys_dir = dir;
}
void set_download_tracking(bool on) {
  std::lock_guard<std::mutex> lock(repo_lock);
  download_tracking = on;
}
void start_reporter() {
  std::lock_guard<std::mutex> lock(reporter_lock);
  if (reporter_running)
    return;
  reporter_stop = false;
  reporter_running = true;
  reporter = std::thread(reporter_loop);
}
void stop_reporter() {
  {
    std::lock_guard<std::mutex> lock(reporter_lock);
    if (!reporter_running)
      return;
    reporter_stop = true;
    reporter_wake.notify_all();
  }
  if (reporter.joinable())
    reporter.join();
  std::lock_guard<std::mutex> lock(reporter_lock);
  reporter_running = false;
}
void set_license_dir(const std::string& dir) {
  std::lock_guard<std::mutex> lock(repo_lock);
  license_dir = dir;
}
void set_license_keys(const std::map<std::string, std::string>& keys) {
  std::lock_guard<std::mutex> lock(repo_lock);
  for (auto& held : license_keys)
    OPENSSL_cleanse(&held.second[0], held.second.size());
  license_keys = keys;
}
std::string effective_trust(const Repo_entry& entry) {
  std::lock_guard<std::mutex> lock(repo_lock);
  return trust_of(entry);
}
void set_timeouts(unsigned long connect, unsigned long transfer) {
  std::lock_guard<std::mutex> lock(operation_lock);
  repo_connect_timeout = connect;
  repo_transfer_timeout = transfer;
}
bool refresh_catalog(std::string* error) {
  std::lock_guard<std::mutex> lock(operation_lock);
  std::vector<std::string> warnings;
  bool ok = refresh(error, &warnings);
  std::string message = "Catalog refreshed";
  for (const std::string& warning : warnings)
    message += "; " + warning;
  set_message(ok ? message : *error);
  return ok;
}
bool action(const std::string& operation, const std::string& spec,
            const std::string& catalog, std::string* result) {
  std::string error, notice, name, version;
  bool ok = false;
  if (!repo_split_spec(spec, &name, &version))
    error = "Invalid plugin name or version: '" + spec + "'";
  else if (operation == "install")
    ok = install(name, &error, &notice, catalog, version);
  else if (operation == "update")
    ok = update(name, &error, &notice, catalog, version);
  else if (operation == "uninstall" && !version.empty())
    error = "marina_uninstall does not take a version";
  else if (operation == "uninstall")
    ok = uninstall(name, &error, &notice, catalog);
  else
    error = "Unknown action";
  *result = ok ? notice : error;
  set_message(*result);
  return ok;
}
std::vector<Repo_entry> snapshot() {
  std::lock_guard<std::mutex> lock(repo_lock);
  return entries;
}
std::string message() {
  std::lock_guard<std::mutex> lock(repo_lock);
  return status_message;
}
Runtime_info runtime_info(const std::string& soname) {
  return host.runtime(soname);
}
bool installed_info(const std::string& soname, std::string* version) {
  struct stat st;
  if (lstat((host.plugin_dir + "/" + soname).c_str(), &st) ||
      !S_ISREG(st.st_mode))
    return false;
  read_installed_version(soname, version);
  return true;
}
bool installed_build(const Repo_entry& entry) {
  std::string version, sha256;
  return read_installed_version(entry.soname, &version, &sha256) &&
         version == entry.version && sha256 == entry.sha256 &&
         installed_catalog(entry.soname) == entry.catalog;
}
bool is_compatible(const Repo_entry& entry) {
  return compatible(entry);
}
}  // namespace marina
