// Copyright (c) 2026 MariaDB Foundation
// Copyright (c) 2026 Frederic Descamps
// SPDX-License-Identifier: GPL-2.0-only

// MySQL has no component service for loading traditional plugins. Keep the
// server-version-dependent adapter here and build against matching sources.
#include "sql/sql_plugin.h"
#include <string>
bool marina_plugin_command(THD* thd, bool install, const std::string& name,
                           const std::string& soname) {
  const LEX_CSTRING plugin_name{name.data(), name.size()};
  if (install) {
    const LEX_STRING library{const_cast<char*>(soname.data()), soname.size()};
    Sql_cmd_install_plugin command(plugin_name, library);
    return command.execute(thd);
  }
  Sql_cmd_uninstall_plugin command(plugin_name);
  return command.execute(thd);
}
