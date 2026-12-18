// Copyright (c) 2026 MariaDB Foundation
// Copyright (c) 2026 Frederic Descamps
// SPDX-License-Identifier: GPL-2.0-only

#define LOG_COMPONENT_TAG "marina"
#include <mysql/components/component_implementation.h>
#include <mysql/components/services/log_builtins.h>
#include <mysql/components/services/component_sys_var_service.h>
#include <mysql/components/services/bits/system_variables_bits.h>
#include <mysql/components/services/component_status_var_service.h>
#include <mysql/components/services/mysql_system_variable.h>
#include <mysql/components/services/mysql_current_thread_reader.h>
#include <mysql/components/services/security_context.h>
#include <mysql/components/services/dynamic_privilege.h>
#include <mysql/components/services/dynamic_loader.h>
#include <mysql/components/services/persistent_dynamic_loader.h>
#include <lex_string.h>
#include <mysql/components/services/mysql_command_services.h>
#include <mysql/components/services/mysql_runtime_error_service.h>
#include <mysql/components/services/udf_registration.h>
#include <mysql/components/services/udf_metadata.h>
#include <mysql/components/services/pfs_plugin_table_service.h>
#include <mysqld_error.h>
#include <mysql/udf_registration_types.h>
#include <mysql/status_var.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include "marina_core.h"
#include "marina_repositories.h"

REQUIRES_SERVICE_PLACEHOLDER(component_sys_variable_register);
REQUIRES_SERVICE_PLACEHOLDER(component_sys_variable_unregister);
REQUIRES_SERVICE_PLACEHOLDER(mysql_system_variable_reader);
REQUIRES_SERVICE_PLACEHOLDER(status_variable_registration);
REQUIRES_SERVICE_PLACEHOLDER(mysql_current_thread_reader);
REQUIRES_SERVICE_PLACEHOLDER(mysql_thd_security_context);
REQUIRES_SERVICE_PLACEHOLDER(global_grants_check);
REQUIRES_SERVICE_PLACEHOLDER(mysql_security_context_options);
REQUIRES_SERVICE_PLACEHOLDER(dynamic_loader_query);
REQUIRES_SERVICE_PLACEHOLDER(persistent_dynamic_loader);
REQUIRES_SERVICE_PLACEHOLDER(dynamic_loader_metadata_query);
REQUIRES_SERVICE_PLACEHOLDER(dynamic_privilege_register);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_factory);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_options);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_query);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_query_result);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_field_info);
REQUIRES_SERVICE_PLACEHOLDER(mysql_command_error_info);
REQUIRES_SERVICE_PLACEHOLDER(mysql_runtime_error);
REQUIRES_SERVICE_PLACEHOLDER(udf_registration);
REQUIRES_SERVICE_PLACEHOLDER(mysql_udf_metadata);
REQUIRES_SERVICE_PLACEHOLDER(pfs_plugin_table_v1);
REQUIRES_SERVICE_PLACEHOLDER(pfs_plugin_column_string_v2);

REQUIRES_SERVICE_PLACEHOLDER(log_builtins);
REQUIRES_SERVICE_PLACEHOLDER(log_builtins_string);
SERVICE_TYPE(log_builtins) * log_bi;
SERVICE_TYPE(log_builtins_string) * log_bs;

bool marina_plugin_command(THD*, bool, const std::string&, const std::string&);

namespace {
constexpr char privilege[] = "MARINA_ADMIN";
std::mutex settings_lock;
bool auto_refresh = true, refresh_switch = false;
// Identify this server to the catalogs that announce a download tracker, and
// report installs and updates to them (see marina::set_download_tracking).
bool download_tracking = true;
// While the component registers its variables, persisted values are applied
// without a session to check privileges against.
bool initializing = true;
unsigned long connect_timeout = 10, transfer_timeout = 120;
unsigned long catalog_conflict = REPO_CONFLICT_NEWEST;
// Background refresh: every refresh_interval seconds (0 turns it off, values
// below REFRESH_INTERVAL_MIN count as that), measured from the last automatic
// refresh. A failed refresh keeps the previous catalog, as marina.refresh does.
const unsigned long REFRESH_INTERVAL_MIN = 60;
unsigned long refresh_interval = 0;
std::mutex refresher_lock;
std::condition_variable refresher_wake;
bool refresher_stop = false;
std::thread refresher;
const char* catalog_conflict_names[] = {"ERROR", "NEWEST", "FIRST", nullptr};
TYPE_LIB catalog_conflict_typelib = {
    sizeof(catalog_conflict_names) / sizeof(catalog_conflict_names[0]) - 1,
    "catalog_conflict_typelib", catalog_conflict_names, nullptr};
// How federated catalogs' trust labels are read; see marina::set_trust_policy.
unsigned long federated_trust = 0;
const char* federated_trust_names[] = {"LOCAL_KEYS", "NONE", nullptr};
TYPE_LIB federated_trust_typelib = {
    sizeof(federated_trust_names) / sizeof(federated_trust_names[0]) - 1,
    "federated_trust_typelib", federated_trust_names, nullptr};
char* config_file = nullptr;
char* trusted_keys_dir = nullptr;
char* license_dir = nullptr;
bool table_registered = false, status_registered = false,
     privilege_registered = false;
std::vector<const char*> variables;

void sql_error(const std::string& text) {
  mysql_error_service_emit_printf(mysql_service_mysql_runtime_error,
                                  ER_UDF_ERROR, 0, "marina", text.c_str());
}
bool authorized(MYSQL_THD thd = nullptr) {
  if (!thd && mysql_service_mysql_current_thread_reader->get(&thd))
    return false;
  Security_context_handle context = nullptr;
  return thd && !mysql_service_mysql_thd_security_context->get(thd, &context) &&
         context &&
         mysql_service_global_grants_check->has_global_grant(
             context, privilege, sizeof(privilege) - 1);
}

// A private local session prevents implicit commits and SQL state changes in
// the invoking session. The command service defaults to its internal service
// account.
class Sql {
  MYSQL_H handle = nullptr;
  std::string user, hostname;

 public:
  explicit Sql(bool as_caller = false) {
    if (as_caller) {
      MYSQL_THD thd = nullptr;
      Security_context_handle context = nullptr;
      MYSQL_LEX_CSTRING account{}, account_host{};
      if (mysql_service_mysql_current_thread_reader->get(&thd) || !thd ||
          mysql_service_mysql_thd_security_context->get(thd, &context) ||
          mysql_service_mysql_security_context_options->get(
              context, "priv_user", &account) ||
          mysql_service_mysql_security_context_options->get(
              context, "priv_host", &account_host))
        throw std::runtime_error("Cannot read invoking account");
      user.assign(account.str, account.length);
      hostname.assign(account_host.str, account_host.length);
    }
    if (mysql_service_mysql_command_factory->init(&handle) || !handle)
      throw std::runtime_error("Cannot create internal SQL session");
    if ((as_caller &&
         (mysql_service_mysql_command_options->set(
              handle, MYSQL_COMMAND_USER_NAME, user.c_str()) ||
          mysql_service_mysql_command_options->set(
              handle, MYSQL_COMMAND_HOST_NAME, hostname.c_str()))) ||
        mysql_service_mysql_command_factory->connect(handle)) {
      mysql_service_mysql_command_factory->close(handle);
      handle = nullptr;
      throw std::runtime_error("Cannot connect internal SQL session");
    }
  }
  ~Sql() {
    if (handle)
      mysql_service_mysql_command_factory->close(handle);
  }
  Sql(const Sql&) = delete;
  using Rows = std::vector<std::vector<std::string>>;
  Rows query(const std::string& query) {
    if (mysql_service_mysql_command_query->query(handle, query.data(),
                                                 query.size())) {
      char buffer[2048] = {};
      char* error = buffer;
      mysql_service_mysql_command_error_info->sql_error(handle, &error);
      throw std::runtime_error(std::string("Local SQL failed: ") + error);
    }
    MYSQL_RES_H result = nullptr;
    if (mysql_service_mysql_command_query_result->store_result(handle, &result))
      throw std::runtime_error("Cannot read SQL result");
    struct Result_guard {
      MYSQL_RES_H value;
      ~Result_guard() {
        if (value)
          mysql_service_mysql_command_query_result->free_result(value);
      }
    } guard{result};
    Rows rows;
    if (!result)
      return rows;
    unsigned int columns = 0;
    if (mysql_service_mysql_command_field_info->num_fields(result, &columns))
      throw std::runtime_error("Cannot read SQL result metadata");
    for (;;) {
      MYSQL_ROW_H row = nullptr;
      if (mysql_service_mysql_command_query_result->fetch_row(result, &row))
        throw std::runtime_error("Cannot fetch SQL row");
      if (!row)
        break;
      unsigned long* lengths = nullptr;
      if (mysql_service_mysql_command_query_result->fetch_lengths(result,
                                                                  &lengths))
        throw std::runtime_error("Cannot read SQL column lengths");
      std::vector<std::string> values;
      for (unsigned int i = 0; i < columns; ++i)
        values.emplace_back(row[i] ? std::string(row[i], lengths[i]) : "");
      rows.push_back(std::move(values));
    }
    return rows;
  }
};

std::string component_urn(const std::string& soname) {
  return "file://" + soname.substr(0, soname.size() - 3);
}
marina::Runtime_info runtime(const std::string& soname) {
  marina::Runtime_info info;
  my_h_component_iterator iterator = nullptr;
  if (mysql_service_dynamic_loader_query->create(&iterator))
    throw std::runtime_error("Cannot inspect component registry");
  struct Iterator_guard {
    my_h_component_iterator value;
    ~Iterator_guard() { mysql_service_dynamic_loader_query->release(value); }
  };
  {
    Iterator_guard guard{iterator};
    while (!mysql_service_dynamic_loader_query->is_valid(iterator)) {
      const char *name = nullptr, *urn = nullptr;
      if (mysql_service_dynamic_loader_query->get(iterator, &name, &urn))
        throw std::runtime_error("Cannot read component registry");
      if (urn && component_urn(soname) == urn) {
        // The component registry has no notion of type; the catalog's
        // plugin_types (e.g. FUNCTION) stays authoritative for components.
        info.loaded = true;
        const char* value = nullptr;
        if (!mysql_service_dynamic_loader_metadata_query->get_value(
                iterator, "mysql.version", &value))
          info.version = value;
        if (!mysql_service_dynamic_loader_metadata_query->get_value(
                iterator, "mysql.license", &value))
          info.license = value;
        return info;
      }
      mysql_service_dynamic_loader_query->next(iterator);
    }
  }
  Sql sql;
  auto plugins = sql.query(
      "SELECT PLUGIN_NAME, PLUGIN_VERSION, PLUGIN_TYPE, PLUGIN_LICENSE "
      "FROM information_schema.PLUGINS WHERE PLUGIN_LIBRARY='" +
      soname + "'");
  for (const auto& row : plugins) {
    info.loaded = true;
    info.plugin_names.push_back(row[0]);
    if (info.version.empty())
      info.version = row[1];
    if (!info.types.empty())
      info.types += ", ";
    info.types += row[2];
    info.license = row[3];
  }
  return info;
}
std::vector<std::string> plugin_names(const std::string& names) {
  std::vector<std::string> result;
  size_t begin = 0;
  do {
    auto end = names.find(',', begin);
    result.push_back(names.substr(begin, end - begin));
    if (end == std::string::npos)
      break;
    begin = end + 1;
  } while (true);
  return result;
}
// INSTALL COMPONENT is prohibited by MySQL's pluggable SQL protocol. Invoke
// the persistent loader in a private session through a guarded internal UDF.
// The thread-local request cannot be set by SQL and exists only during load().
struct Component_request {
  std::string urn;
  bool installing;
  std::string plugin_name, soname;
};
thread_local const Component_request* component_request = nullptr;
bool worker_init(UDF_INIT* init, UDF_ARGS* args, char* error) {
  if (args->arg_count || !component_request) {
    std::strcpy(error,
                "This function is reserved for Marina's internal session");
    return true;
  }
  init->const_item = false;
  init->maybe_null = false;
  return false;
}
long long worker_udf(UDF_INIT*, UDF_ARGS*, unsigned char*,
                     unsigned char* error) {
  if (!component_request) {
    *error = 1;
    return 0;
  }
  MYSQL_THD thd = nullptr;
  if (mysql_service_mysql_current_thread_reader->get(&thd) || !thd) {
    *error = 1;
    return 0;
  }
  const char* urn = component_request->urn.c_str();
  bool failed;
  if (!component_request->plugin_name.empty())
    failed = marina_plugin_command(thd, component_request->installing,
                                   component_request->plugin_name,
                                   component_request->soname);
  else
    failed =
        component_request->installing
            ? mysql_service_persistent_dynamic_loader->load(thd, &urn, 1)
            : mysql_service_persistent_dynamic_loader->unload(thd, &urn, 1);
  if (failed)
    *error = 1;
  return failed ? 0 : 1;
}
bool load(const char* command, const marina::Repo_entry& entry,
          std::string* error) {
  try {
    Sql sql(true);
    bool installing = std::strcmp(command, "INSTALL") == 0;
    auto run = [&](bool install, const std::string& plugin_name = "") {
      Component_request request{component_urn(entry.soname), install,
                                plugin_name, entry.soname};
      struct Request_guard {
        explicit Request_guard(const Component_request* r) {
          component_request = r;
        }
        ~Request_guard() { component_request = nullptr; }
      } guard{&request};
      auto result = sql.query("SELECT marina_component_action()");
      if (result.empty() || result[0][0] != "1")
        throw std::runtime_error("Library loader failed");
    };
    if (entry.kind == "component") {
      run(installing);
    } else {
      if (installing && entry.plugin_names.empty())
        throw std::runtime_error(
            "Catalog entry lacks plugin_names; MySQL cannot install it");
      auto before = runtime(entry.soname);
      auto names =
          installing ? plugin_names(entry.plugin_names) : before.plugin_names;
      std::vector<std::string> changed;
      try {
        for (const auto& name : names) {
          if (installing &&
              std::find(before.plugin_names.begin(), before.plugin_names.end(),
                        name) != before.plugin_names.end())
            continue;
          run(installing, name);
          changed.push_back(name);
        }
      } catch (const std::exception& failure) {
        std::string detail = failure.what();
        for (auto it = changed.rbegin(); it != changed.rend(); ++it) {
          try {
            run(!installing, *it);
          } catch (const std::exception& rollback) {
            detail += "; rollback failed: ";
            detail += rollback.what();
          }
        }
        throw std::runtime_error(detail);
      }
    }
    return true;
  } catch (const std::exception& failure) {
    *error = failure.what();
    return false;
  }
}

// Components have no supported API for mysqld's original option-file list.
// On Linux, recover explicit defaults switches from the process command line.
std::vector<std::string> config_paths() {
  if (config_file && *config_file)
    return {config_file};
  std::ifstream cmdline("/proc/self/cmdline", std::ios::binary);
  if (!cmdline)
    throw std::runtime_error(
        "Cannot read /proc/self/cmdline; set marina.config_file");
  std::string arg, defaults, extra;
  bool no_defaults = false;
  while (std::getline(cmdline, arg, '\0')) {
    if (arg == "--no-defaults")
      no_defaults = true;
    else if (arg.compare(0, 16, "--defaults-file=") == 0)
      defaults = arg.substr(16);
    else if (arg.compare(0, 22, "--defaults-extra-file=") == 0)
      extra = arg.substr(22);
    else if (arg == "--defaults-file")
      std::getline(cmdline, defaults, '\0');
    else if (arg == "--defaults-extra-file")
      std::getline(cmdline, extra, '\0');
  }
  if (no_defaults)
    return {};
  if (!defaults.empty())
    return {defaults};
  std::vector<std::string> paths;
  auto optional = [&paths](const std::string& path) {
    struct stat st;
    if (!stat(path.c_str(), &st))
      paths.push_back(path);
  };
  optional("/etc/my.cnf");
  optional("/etc/mysql/my.cnf");
  // The rpm and deb install marina.cnf in /etc/my.cnf.d, which MySQL's own
  // configuration does not include (neither the RPM's /etc/my.cnf nor the
  // deb's /etc/mysql/my.cnf). Read it anyway: mysqld ignores [marina:NAME]
  // groups, and a section also reached through an !includedir is read again
  // with the same values, which changes nothing.
  if (DIR* dir = opendir("/etc/my.cnf.d")) {
    std::vector<std::string> cnf;
    while (struct dirent* entry = readdir(dir)) {
      const std::string name = entry->d_name;
      if (name.size() > 4 && name.compare(name.size() - 4, 4, ".cnf") == 0)
        cnf.push_back("/etc/my.cnf.d/" + name);
    }
    closedir(dir);
    std::sort(cnf.begin(), cnf.end());
    for (const std::string& path : cnf)
      optional(path);
  }
#ifdef MARINA_SYSCONFDIR
  const std::string configured = std::string(MARINA_SYSCONFDIR) + "/my.cnf";
  if (configured != "/etc/my.cnf" && configured != "/etc/mysql/my.cnf")
    optional(configured);
#endif
  const char* home = std::getenv("MYSQL_HOME");
  if (home)
    optional(std::string(home) + "/my.cnf");
  if (!extra.empty())
    paths.push_back(extra);
  home = std::getenv("HOME");
  if (home)
    optional(std::string(home) + "/.my.cnf");
  return paths;
}
std::string server_variable(const char* name) {
  char buffer[4096];
  void* value = buffer;
  size_t length = sizeof(buffer);
  if (mysql_service_mysql_system_variable_reader->get(
          nullptr, "GLOBAL", "mysql_server", name, &value, &length))
    throw std::runtime_error(std::string("Cannot read server variable: ") +
                             name);
  return std::string(static_cast<char*>(value), length);
}
void configure_host() {
  marina::Host host;
  static const std::string plugin_dir = server_variable("plugin_dir");
  static const std::string version = server_variable("version");
  static const std::string server_uuid = server_variable("server_uuid");
  host.plugin_dir = plugin_dir;
  host.server_version = version;
  host.server_uuid = server_uuid;
  host.warning = [](const std::string& text) {
    LogComponentErr(WARNING_LEVEL, ER_LOG_PRINTF_MSG, text.c_str());
  };
  host.config_files = config_paths();
  host.load = load;
  host.runtime = runtime;
  marina::configure(std::move(host));
  marina::set_timeouts(connect_timeout, transfer_timeout);
  marina::set_conflict_policy(catalog_conflict);
  marina::set_trust_policy(federated_trust);
  marina::set_trusted_keys_dir(trusted_keys_dir ? trusted_keys_dir : "");
  marina::set_license_dir(license_dir ? license_dir : "");
  marina::set_download_tracking(download_tracking);
}
bool refresh_catalog(std::string* error) {
  std::lock_guard<std::mutex> lock(settings_lock);
  configure_host();
  return marina::refresh_catalog(error);
}

bool udf_init(UDF_INIT* init, UDF_ARGS* args, char* error) {
  if (!authorized()) {
    std::strcpy(error, "MARINA_ADMIN privilege is required");
    return true;
  }
  if (args->arg_count < 1 || args->arg_count > 2) {
    std::strcpy(error, "Expected name and optional repository name");
    return true;
  }
  for (unsigned i = 0; i < args->arg_count; ++i)
    if (args->arg_type[i] != STRING_RESULT) {
      std::strcpy(error, "Arguments must be strings");
      return true;
    }
  init->maybe_null = false;
  init->const_item = false;
  init->max_length = 65535;
  init->ptr = nullptr;
  if (mysql_service_mysql_udf_metadata->result_set(
          init, "charset", const_cast<char*>("utf8mb4"))) {
    std::strcpy(error, "Cannot set result character set");
    return true;
  }
  try {
    init->ptr = reinterpret_cast<char*>(new std::string);
  } catch (...) {
    std::strcpy(error, "Out of memory");
    return true;
  }
  return false;
}
void udf_deinit(UDF_INIT* init) {
  delete reinterpret_cast<std::string*>(init->ptr);
}
char* execute(const char* operation, UDF_INIT* init, UDF_ARGS* args,
              unsigned long* length, unsigned char* is_null,
              unsigned char* error) {
  *error = 0;
  *is_null = 0;
  try {
    if (!authorized())
      throw std::runtime_error("MARINA_ADMIN privilege is required");
    std::string name, version;
    for (unsigned i = 0; i < args->arg_count; ++i)
      if (!args->args[i] ||
          !(i ? repo_catalog_valid(
                    std::string(args->args[i], args->lengths[i]))
              : repo_split_spec(std::string(args->args[i], args->lengths[i]),
                                &name, &version)))
        throw std::runtime_error(
            "Arguments must be nonempty valid names (at most 128 characters)");
    auto& result = *reinterpret_cast<std::string*>(init->ptr);
    std::lock_guard<std::mutex> lock(settings_lock);
    if (!marina::action(operation, std::string(args->args[0], args->lengths[0]),
                        args->arg_count == 2
                            ? std::string(args->args[1], args->lengths[1])
                            : "",
                        &result))
      throw std::runtime_error(result);
    *length = result.size();
    return const_cast<char*>(result.data());
  } catch (const std::exception& failure) {
    sql_error(failure.what());
  } catch (...) {
    sql_error("Unexpected component exception");
  }
  *error = 1;
  *length = 0;
  return nullptr;
}
#define ACTION_UDF(name)                                          \
  char* name##_udf(UDF_INIT* init, UDF_ARGS* args, char*,         \
                   unsigned long* length, unsigned char* is_null, \
                   unsigned char* error) {                        \
    return execute(#name, init, args, length, is_null, error);    \
  }
ACTION_UDF(install)
ACTION_UDF(update)
ACTION_UDF(uninstall)
struct Udf {
  const char* name;
  Udf_func_any function;
  bool registered;
};
Udf udfs[] = {
    {"marina_component_action", reinterpret_cast<Udf_func_any>(worker_udf),
     false},
    {"marina_install", reinterpret_cast<Udf_func_any>(install_udf), false},
    {"marina_update", reinterpret_cast<Udf_func_any>(update_udf), false},
    {"marina_uninstall", reinterpret_cast<Udf_func_any>(uninstall_udf), false}};

// Each cursor owns a catalog snapshot. Concurrent refresh cannot invalidate it.
constexpr size_t column_count = 27;
using Row = std::array<std::string, column_count>;
struct Cursor {
  size_t position = 0, next = 0;
  std::vector<Row> rows;
};
PSI_table_handle* open_table(PSI_pos** position) {
  try {
    auto cursor = std::make_unique<Cursor>();
    std::lock_guard<std::mutex> lock(settings_lock);
    for (const auto& entry : marina::snapshot()) {
      auto info = marina::runtime_info(entry.soname);
      std::string version;
      bool installed = marina::installed_info(entry.soname, &version);
      if (!info.version.empty())
        version = info.version;
      cursor->rows.push_back(
          {entry.catalog,
           entry.origin.empty() ? std::string()
                                : entry.origin + " (" + entry.origin_url + ")",
           entry.name,
           entry.repository,
           entry.version,
           entry.mysql_version,
           entry.architecture,
           entry.soname,
           entry.download_url,
           entry.sha256,
           entry.archive_type,
           entry.archive_member,
           marina::is_compatible(entry) ? "YES" : "NO",
           installed ? "YES" : "NO",
           info.loaded ? "YES" : "NO",
           version,
           installed && marina::installed_build(entry) ? "YES" : "NO",
           !info.types.empty()           ? info.types
           : !entry.plugin_types.empty() ? entry.plugin_types
           : entry.kind == "component"   ? "COMPONENT"
                                         : "",
           info.license.empty() ? entry.license : info.license,
           entry.maturity,
           entry.description,
           entry.dependencies,
           entry.kind,
           entry.plugin_names,
           marina::effective_trust(entry),
           entry.trust,
           entry.foundry_build == "yes" ? "YES" : "NO"});
    }
    *position = reinterpret_cast<PSI_pos*>(&cursor->position);
    return reinterpret_cast<PSI_table_handle*>(cursor.release());
  } catch (const std::exception& failure) {
    sql_error(failure.what());
    return nullptr;
  } catch (...) {
    return nullptr;
  }
}
void close_table(PSI_table_handle* h) {
  delete reinterpret_cast<Cursor*>(h);
}
int next_row(PSI_table_handle* h) {
  auto& c = *reinterpret_cast<Cursor*>(h);
  c.position = c.next++;
  return c.position < c.rows.size() ? 0 : PFS_HA_ERR_END_OF_FILE;
}
int init_scan(PSI_table_handle*, bool) {
  return 0;
}
int at_row(PSI_table_handle* h) {
  auto& c = *reinterpret_cast<Cursor*>(h);
  return c.position < c.rows.size() ? 0 : PFS_HA_ERR_END_OF_FILE;
}
void reset_scan(PSI_table_handle* h) {
  auto& c = *reinterpret_cast<Cursor*>(h);
  c.position = c.next = 0;
}
int read_column(PSI_table_handle* h, PSI_field* field, unsigned int index) {
  auto& c = *reinterpret_cast<Cursor*>(h);
  if (index >= column_count || c.position >= c.rows.size())
    return PFS_HA_ERR_END_OF_FILE;
  mysql_service_pfs_plugin_column_string_v2->set_varchar_utf8mb4(
      field, c.rows[c.position][index].c_str());
  return 0;
}
unsigned long long row_count() {
  try {
    return marina::snapshot().size();
  } catch (...) {
    return 0;
  }
}
PFS_engine_table_share_proxy table{};
PFS_engine_table_share_proxy* tables[] = {&table};
void prepare_table() {
  table.m_table_name = "marina_catalog";
  table.m_table_name_length = 16;
  table.m_table_definition =
      "CATALOG VARCHAR(128), ORIGIN VARCHAR(2048), NAME VARCHAR(128), REPOSITORY VARCHAR(2048), "
      "PLUGIN_VERSION VARCHAR(255), MYSQL_VERSION VARCHAR(255), ARCHITECTURE "
      "VARCHAR(64), "
      "SONAME VARCHAR(128), DOWNLOAD_URL VARCHAR(2048), SHA256 VARCHAR(64), "
      "ARCHIVE_TYPE VARCHAR(16), ARCHIVE_MEMBER VARCHAR(1024), COMPATIBLE "
      "VARCHAR(3), "
      "INSTALLED VARCHAR(3), LOADED VARCHAR(3), INSTALLED_VERSION "
      "VARCHAR(255), INSTALLED_BUILD VARCHAR(3), "
      "PLUGIN_TYPES VARCHAR(1024), LICENSE VARCHAR(255), MATURITY "
      "VARCHAR(255), "
      "DESCRIPTION VARCHAR(2048), DEPENDENCIES VARCHAR(2048), KIND "
      "VARCHAR(16), PLUGIN_NAMES VARCHAR(2048), TRUST VARCHAR(16), "
      "DECLARED_TRUST VARCHAR(16), FOUNDRY_BUILD VARCHAR(3)";
  table.m_ref_length = sizeof(size_t);
  table.m_acl = READONLY;
  table.get_row_count = row_count;
  auto& proxy = table.m_proxy_engine_table;
  proxy.rnd_next = next_row;
  proxy.rnd_init = init_scan;
  proxy.rnd_pos = at_row;
  proxy.read_column_value = read_column;
  proxy.reset_position = reset_scan;
  proxy.open_table = open_table;
  proxy.close_table = close_table;
}
int show_message(MYSQL_THD, SHOW_VAR* var, char* buffer) {
  try {
    auto text = marina::message();
    std::snprintf(buffer, SHOW_VAR_FUNC_BUFF_SIZE, "%s", text.c_str());
  } catch (...) {
    std::strcpy(buffer, "Cannot read status");
  }
  var->type = SHOW_CHAR;
  var->value = buffer;
  return 0;
}
SHOW_VAR status[] = {{"Marina_message", reinterpret_cast<char*>(show_message),
                      SHOW_FUNC, SHOW_SCOPE_GLOBAL},
                     {nullptr, nullptr, SHOW_UNDEF, SHOW_SCOPE_UNDEF}};
int refresh_check(MYSQL_THD thd, SYS_VAR*, void* save, st_mysql_value* value) {
  try {
    if (!authorized(thd)) {
      sql_error("MARINA_ADMIN privilege is required");
      return 1;
    }
    char buffer[16];
    int length = sizeof(buffer);
    const char* text = value->val_str(value, buffer, &length);
    std::string token = text ? std::string(text, length) : "";
    std::transform(token.begin(), token.end(), token.begin(),
                   [](unsigned char c) { return std::toupper(c); });
    if (token != "ON" && token != "1" && token != "OFF" && token != "0")
      return 1;
    *static_cast<bool*>(save) = token == "ON" || token == "1";
    return 0;
  } catch (...) {
    return 1;
  }
}
void refresh_update(MYSQL_THD, SYS_VAR*, void* value, const void* save) {
  *static_cast<bool*>(value) = false;
  if (!*static_cast<const bool*>(save))
    return;
  try {
    std::string error;
    if (!refresh_catalog(&error))
      sql_error(error);
  } catch (const std::exception& failure) {
    sql_error(failure.what());
  } catch (...) {
    sql_error("Refresh failed");
  }
}
void refresh_interval_update(MYSQL_THD, SYS_VAR*, void* value,
                             const void* save) {
  std::lock_guard<std::mutex> lock(refresher_lock);
  *static_cast<unsigned long*>(value) = *static_cast<const unsigned long*>(save);
  refresher_wake.notify_all();
}
void refresher_loop() {
  auto last = std::chrono::steady_clock::now();
  std::unique_lock<std::mutex> lock(refresher_lock);
  while (!refresher_stop) {
    if (!refresh_interval) {
      refresher_wake.wait(lock);
      continue;
    }
    auto due = last + std::chrono::seconds(
                          std::max(refresh_interval, REFRESH_INTERVAL_MIN));
    if (std::chrono::steady_clock::now() < due) {
      refresher_wake.wait_until(lock, due);
      continue;
    }
    lock.unlock();
    try {
      std::string error;
      refresh_catalog(&error);  // sets Marina_message either way
    } catch (...) {
    }
    lock.lock();
    last = std::chrono::steady_clock::now();
  }
}
void start_refresher() {
  std::lock_guard<std::mutex> lock(refresher_lock);
  refresher_stop = false;
  refresher = std::thread(refresher_loop);
}
void stop_refresher() {
  {
    std::lock_guard<std::mutex> lock(refresher_lock);
    refresher_stop = true;
    refresher_wake.notify_all();
  }
  if (refresher.joinable())
    refresher.join();
}
// Only MARINA_ADMIN may change how far federated catalogs are trusted.
int federated_trust_check(MYSQL_THD thd, SYS_VAR*, void* save,
                          st_mysql_value* value) {
  try {
    if (!initializing && !authorized(thd)) {
      sql_error("MARINA_ADMIN privilege is required");
      return 1;
    }
    long long index = -1;
    if (value->value_type(value) == MYSQL_VALUE_TYPE_STRING) {
      char buffer[32];
      int length = sizeof(buffer);
      const char* text = value->val_str(value, buffer, &length);
      std::string token = text ? std::string(text, length) : "";
      std::transform(token.begin(), token.end(), token.begin(),
                     [](unsigned char c) { return std::toupper(c); });
      for (long long i = 0; federated_trust_names[i]; ++i)
        if (token == federated_trust_names[i])
          index = i;
    } else if (value->val_int(value, &index)) {
      return 1;
    }
    if (index < 0 || index >= (long long)federated_trust_typelib.count)
      return 1;
    *static_cast<unsigned long*>(save) = (unsigned long)index;
    return 0;
  } catch (...) {
    return 1;
  }
}
void federated_trust_update(MYSQL_THD, SYS_VAR*, void* value,
                            const void* save) {
  *static_cast<unsigned long*>(value) = *static_cast<const unsigned long*>(save);
  marina::set_trust_policy(*static_cast<const unsigned long*>(save));
}
void download_tracking_update(MYSQL_THD, SYS_VAR*, void* value,
                              const void* save) {
  *static_cast<bool*>(value) = *static_cast<const bool*>(save);
  marina::set_download_tracking(*static_cast<const bool*>(save));
}
void catalog_conflict_update(MYSQL_THD, SYS_VAR*, void* value,
                             const void* save) {
  *static_cast<unsigned long*>(value) = *static_cast<const unsigned long*>(save);
  marina::set_conflict_policy(*static_cast<const unsigned long*>(save));
}

bool register_variables() {
  BOOL_CHECK_ARG(boolean);
  boolean_check_arg_s yes{true}, no{false};
  STR_CHECK_ARG(string);
  string_check_arg_s file{const_cast<char*>("")},
      keys_dir{const_cast<char*>("/etc/mysql/marina/trusted.d")},
      licenses_dir{const_cast<char*>("/etc/mysql/marina/license.d")};
  using unsigned_long = unsigned long;
  INTEGRAL_CHECK_ARG(unsigned_long);
  unsigned_long_check_arg_s connect{10, 1, 300, 0}, transfer{120, 1, 3600, 0},
      interval{0, 0, 31536000, 0};
  ENUM_CHECK_ARG(enum) conflict{REPO_CONFLICT_NEWEST, &catalog_conflict_typelib},
      trust{0, &federated_trust_typelib};
  auto add = [](const char* name, int flags, const char* description,
                void* argument, void* storage,
                mysql_sys_var_check_func check = nullptr,
                mysql_sys_var_update_func update = nullptr) {
    if (mysql_service_component_sys_variable_register->register_variable(
            "marina", name, flags, description, check, update, argument,
            storage))
      return false;
    variables.push_back(name);
    return true;
  };
  // Read-only settings are configurable at startup / SET PERSIST_ONLY and
  // cannot race with downloads. Repository sections themselves are reread on
  // refresh.
  return add("auto_refresh", PLUGIN_VAR_BOOL | PLUGIN_VAR_READONLY,
             "Refresh signed catalogs during initialization", &yes,
             &auto_refresh) &&
         add("config_file",
             PLUGIN_VAR_STR | PLUGIN_VAR_MEMALLOC | PLUGIN_VAR_READONLY,
             "Optional explicit repository option file", &file, &config_file) &&
         add("connect_timeout",
             PLUGIN_VAR_LONG | PLUGIN_VAR_UNSIGNED | PLUGIN_VAR_READONLY,
             "HTTPS connection timeout in seconds", &connect,
             &connect_timeout) &&
         add("transfer_timeout",
             PLUGIN_VAR_LONG | PLUGIN_VAR_UNSIGNED | PLUGIN_VAR_READONLY,
             "HTTPS transfer timeout in seconds", &transfer,
             &transfer_timeout) &&
         add("refresh", PLUGIN_VAR_BOOL,
             "Set ON to reread and verify all catalog repositories", &no,
             &refresh_switch, refresh_check, refresh_update) &&
         add("catalog_conflict", PLUGIN_VAR_ENUM | PLUGIN_VAR_RQCMDARG,
             "Name found in several catalogs without a catalog argument: "
             "ERROR requires one, NEWEST picks the highest version, FIRST "
             "picks the first configured catalog",
             &conflict, &catalog_conflict, nullptr, catalog_conflict_update) &&
         add("refresh_interval",
             PLUGIN_VAR_LONG | PLUGIN_VAR_UNSIGNED | PLUGIN_VAR_RQCMDARG,
             "Refresh the catalogs every this many seconds; 0 turns automatic "
             "refresh off, values below 60 count as 60",
             &interval, &refresh_interval, nullptr, refresh_interval_update) &&
         add("trusted_keys_dir",
             PLUGIN_VAR_STR | PLUGIN_VAR_MEMALLOC | PLUGIN_VAR_READONLY,
             "Directory of Minisign public keys (*.pub), each trusted as its "
             ".trust file says (verified without one): a federated catalog "
             "whose key is there keeps its trust labels that far under "
             "federated_trust=LOCAL_KEYS",
             &keys_dir, &trusted_keys_dir) &&
         add("license_dir",
             PLUGIN_VAR_STR | PLUGIN_VAR_MEMALLOC | PLUGIN_VAR_READONLY,
             "Directory of license keys for encrypted builds, one "
             "<key_id>.key file each, root-owned and closed to other users",
             &licenses_dir, &license_dir) &&
         add("federated_trust", PLUGIN_VAR_ENUM | PLUGIN_VAR_RQCMDARG,
             "Trust labels of federated catalogs: LOCAL_KEYS keeps them as "
             "far as the local trust of the catalog's key in trusted_keys_dir "
             "goes, NONE never; builds whose label is not kept count as "
             "community",
             &trust, &federated_trust, federated_trust_check,
             federated_trust_update) &&
         add("download_tracking", PLUGIN_VAR_BOOL | PLUGIN_VAR_RQCMDARG,
             "Identify this server to the catalogs that announce a download "
             "tracker, and report each install and update to them",
             &yes, &download_tracking, nullptr, download_tracking_update);
}
bool cleanup() {
  // Never unload code while a UDF is in use. Keep remaining registrations
  // tracked so a later UNINSTALL attempt can complete cleanup.
  bool busy = false;
  for (auto& udf : udfs)
    if (udf.registered) {
      int present = 0;
      if (mysql_service_udf_registration->udf_unregister(udf.name, &present))
        busy = true;
      else
        udf.registered = false;
    }
  if (busy)
    return true;
  if (table_registered) {
    if (mysql_service_pfs_plugin_table_v1->delete_tables(tables, 1))
      return true;
    table_registered = false;
  }
  if (status_registered) {
    if (mysql_service_status_variable_registration->unregister_variable(status))
      return true;
    status_registered = false;
  }
  while (!variables.empty()) {
    if (mysql_service_component_sys_variable_unregister->unregister_variable(
            "marina", variables.back()))
      return true;
    variables.pop_back();
  }
  if (privilege_registered) {
    if (mysql_service_dynamic_privilege_register->unregister_privilege(
            privilege, sizeof(privilege) - 1))
      return true;
    privilege_registered = false;
  }
  return false;
}
mysql_service_status_t component_init() {
  initializing = true;
  try {
    log_bi = mysql_service_log_builtins;
    log_bs = mysql_service_log_builtins_string;
    if (mysql_service_dynamic_privilege_register->register_privilege(
            privilege, sizeof(privilege) - 1))
      throw std::runtime_error("Cannot register MARINA_ADMIN");
    privilege_registered = true;
    if (!register_variables())
      throw std::runtime_error("Cannot register variables");
    initializing = false;
    configure_host();
    prepare_table();
    if (mysql_service_pfs_plugin_table_v1->add_tables(tables, 1))
      throw std::runtime_error(
          "Cannot register performance_schema.marina_catalog");
    table_registered = true;
    if (mysql_service_status_variable_registration->register_variable(status)) {
      cleanup();
      return 1;
    }
    status_registered = true;
    for (auto& udf : udfs) {
      if (mysql_service_udf_registration->udf_register(
              udf.name,
              udf.function == reinterpret_cast<Udf_func_any>(worker_udf)
                  ? INT_RESULT
                  : STRING_RESULT,
              udf.function,
              udf.function == reinterpret_cast<Udf_func_any>(worker_udf)
                  ? worker_init
                  : udf_init,
              udf.function == reinterpret_cast<Udf_func_any>(worker_udf)
                  ? nullptr
                  : udf_deinit)) {
        cleanup();
        return 1;
      }
      udf.registered = true;
    }
    if (auto_refresh) {
      std::string error;
      marina::refresh_catalog(&error);
    }
    // Read the server variables here: the refresher has no session.
    {
      std::lock_guard<std::mutex> lock(settings_lock);
      configure_host();
    }
    start_refresher();
    marina::start_reporter();
    return 0;
  } catch (const std::exception& failure) {
    LogComponentErr(ERROR_LEVEL, ER_LOG_PRINTF_MSG, failure.what());
    cleanup();
    return 1;
  } catch (...) {
    cleanup();
    return 1;
  }
}
mysql_service_status_t component_deinit() {
  try {
    stop_refresher();
    marina::stop_reporter();
    const bool failed = cleanup();
    if (failed) {  // the component stays loaded
      start_refresher();
      marina::start_reporter();
    }
    return failed ? 1 : 0;
  } catch (...) {
    return 1;
  }
}
}  // namespace

BEGIN_COMPONENT_PROVIDES(marina)
END_COMPONENT_PROVIDES();
BEGIN_COMPONENT_REQUIRES(marina)
REQUIRES_SERVICE(log_builtins), REQUIRES_SERVICE(log_builtins_string),
    REQUIRES_SERVICE(component_sys_variable_register),
    REQUIRES_SERVICE(component_sys_variable_unregister),
    REQUIRES_SERVICE(mysql_system_variable_reader),
    REQUIRES_SERVICE(status_variable_registration),
    REQUIRES_SERVICE(mysql_current_thread_reader),
    REQUIRES_SERVICE(mysql_thd_security_context),
    REQUIRES_SERVICE(global_grants_check),
    REQUIRES_SERVICE(mysql_security_context_options),
    REQUIRES_SERVICE(dynamic_loader_query),
    REQUIRES_SERVICE(persistent_dynamic_loader),
    REQUIRES_SERVICE(dynamic_loader_metadata_query),
    REQUIRES_SERVICE(dynamic_privilege_register),
    REQUIRES_SERVICE(mysql_command_factory),
    REQUIRES_SERVICE(mysql_command_options),
    REQUIRES_SERVICE(mysql_command_query),
    REQUIRES_SERVICE(mysql_command_query_result),
    REQUIRES_SERVICE(mysql_command_field_info),
    REQUIRES_SERVICE(mysql_command_error_info),
    REQUIRES_SERVICE(mysql_runtime_error), REQUIRES_SERVICE(udf_registration),
    REQUIRES_SERVICE(mysql_udf_metadata), REQUIRES_SERVICE(pfs_plugin_table_v1),
    REQUIRES_SERVICE(pfs_plugin_column_string_v2), END_COMPONENT_REQUIRES();
BEGIN_COMPONENT_METADATA(marina)
METADATA("mysql.author", "lefred"), METADATA("mysql.license", "GPL"),
    METADATA("marina.version", MARINA_COMPONENT_VERSION),
    END_COMPONENT_METADATA();
DECLARE_COMPONENT(marina, "mysql:marina")
component_init, component_deinit END_DECLARE_COMPONENT();
DECLARE_LIBRARY_COMPONENTS& COMPONENT_REF(marina) END_DECLARE_LIBRARY_COMPONENTS
