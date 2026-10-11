# Marina MySQL component - mysql-component-marina

![mysql-component-marina](logo/marina_logo_mysql.png)

`component_marina` is the self-service MySQL component of Marina, the MySQL
counterpart of `mariadb-plugin-marina`.
It reads one or more signed plugin catalogs, shows them in
`performance_schema.marina_catalog`, and lets a privileged user install,
update, and uninstall MySQL components and plugins from SQL:

```sql
SELECT NAME, KIND, PLUGIN_VERSION, INSTALLED, COMPATIBLE FROM performance_schema.marina_catalog;
SELECT marina_install('uuid_v7');
```

Every catalog is verified with Minisign against a public key you trust locally,
and every download is checked against the SHA-256 recorded in that signed
catalog before anything is written to the plugin directory.

Catalog entries can be either:

| Kind | Loaded with | Needs |
| --- | --- | --- |
| MySQL component (`kind: "component"`) | `INSTALL COMPONENT` (persistent) | the library only |
| traditional MySQL plugin (`kind: "plugin"`) | `INSTALL PLUGIN ... SONAME` | `plugin_names`: the comma-separated plugin names to install |

Catalogs are typically published by Marina Server,
but any HTTPS location serving a signed `catalog.json` works. The same catalog
can serve MariaDB and MySQL builds side by side.

> **Status:** early development (`0.2.1`). Only MySQL builds from a catalog are
> used; entries built for MariaDB are skipped, so they are never listed or
> installed and cannot make the rest of the catalog unusable.

## Quick start

1. **Install the component library.** Build it against the exact MySQL
   version you run (see [Building from source](#building-from-source)) and
   copy `component_marina.so` into the server's plugin directory:

   ```sql
   SELECT @@plugin_dir;
   ```

2. **Trust a catalog.** Obtain the catalog's Minisign public key through a
   channel you trust, and install it where only root can change it:

   ```sh
   sudo install -d -o root -g root -m 0755 /etc/mysql/marina
   sudo install -o root -g root -m 0644 catalog.pub /etc/mysql/marina/community.pub
   ```

3. **Declare the repository** in a file the server reads, for example
   `/etc/my.cnf`:

   ```ini
   [marina:community]
   catalog_url=https://marina.example.com/catalog.json
   trusted_key_file=/etc/mysql/marina/community.pub
   ```

4. **Load the component** and grant its privilege to the accounts that manage
   plugins:

   ```sql
   INSTALL COMPONENT 'file://component_marina';
   GRANT MARINA_ADMIN ON *.* TO 'dba'@'localhost';
   ```

   `INSTALL COMPONENT` is persistent: the component is loaded again at every
   restart.

5. **Browse and install:**

   ```sql
   SHOW GLOBAL STATUS LIKE 'Marina_message';
   SELECT NAME, CATALOG, KIND, PLUGIN_VERSION, COMPATIBLE
     FROM performance_schema.marina_catalog
    WHERE COMPATIBLE = 'YES';
   SELECT marina_install('uuid_v7');
   ```

## Configuring repositories

Each repository is a `[marina:NAME]` section, in the same format as the
MariaDB plugin. `NAME` becomes the value of the `CATALOG` column and the
optional repository argument of the SQL functions.

| Option | Required | Meaning |
| --- | --- | --- |
| `catalog_url` | yes | HTTPS URL of `catalog.json`. The signature is fetched from the same URL with `.minisig` appended. |
| `trusted_key_file` | yes | Absolute path of the Minisign public key that must have signed this catalog. |

Unlike the MariaDB plugin, the component has no `enabled` option: to disable a
repository, remove or comment out its section. Unknown options inside a
`[marina:...]` section are rejected so typos are not silently ignored.

Several repositories can be configured side by side, each with its own key:

```ini
[marina:community]
catalog_url=https://marina.mariadb.org:8443/catalog.json
trusted_key_file=/etc/mysql/marina/community.pub

[marina:internal]
catalog_url=https://plugins.corp.example/catalog.json
trusted_key_file=/etc/mysql/marina/internal.pub
```

Sections are read from the server's option files. The component finds them
from the server's command line (`/proc/self/cmdline`):

- with `--no-defaults`, nothing is read;
- with `--defaults-file`, only that file is read;
- otherwise `/etc/my.cnf`, `/etc/mysql/my.cnf`, the build's configured
  `my.cnf` location, `$MYSQL_HOME/my.cnf`, the `--defaults-extra-file`, and
  `~/.my.cnf` are read, when they exist.

Set `marina.config_file` to read one explicit file instead, for example when
the server's command line is not readable. `!include` and `!includedir` are
followed; included directories are read in name order and only `*.cnf` files
are used. Like the server itself, Marina skips world-writable option files.

Sections are kept in the order they are first read; this order is what
`marina.catalog_conflict=FIRST` uses. Repository files are read on every
refresh, so a new or changed repository
takes effect after the next `SET GLOBAL marina.refresh = ON`.

## SQL reference

### `performance_schema.marina_catalog`

One row per MySQL build in the loaded catalogs. The table is read-only and each
query reads a consistent snapshot of the catalog.

| Column | Description |
| --- | --- |
| `CATALOG` | Repository (`[marina:NAME]`) the build comes from. |
| `NAME` | Plugin or component name, as used by the SQL functions. |
| `REPOSITORY` | Source repository URL. |
| `PLUGIN_VERSION` | Version published in the catalog. |
| `MYSQL_VERSION` | MySQL version the build targets, or `any`. |
| `ARCHITECTURE` | CPU architecture the build targets, or `any`. |
| `SONAME` | Library file name in the plugin directory. |
| `DOWNLOAD_URL`, `SHA256` | Where the build is downloaded from and its expected checksum. |
| `ARCHIVE_TYPE`, `ARCHIVE_MEMBER` | For `tar.gz` builds, the library's path inside the archive. |
| `COMPATIBLE` | `YES` when the build matches this server (see below). |
| `INSTALLED` | `YES` when the library exists in the plugin directory. |
| `LOADED` | `YES` when the server currently has the component or plugin loaded. |
| `INSTALLED_VERSION` | Version recorded at installation, or reported by the loaded library. |
| `PLUGIN_TYPES` | For loaded traditional plugins, the types the server reports; otherwise the catalog's types (e.g. `FUNCTION` for a component registering SQL functions). `COMPONENT` when the catalog gives none for a component. |
| `LICENSE`, `MATURITY` | From the loaded library when available, otherwise from the catalog. |
| `DESCRIPTION` | Catalog description. |
| `DEPENDENCIES` | Runtime dependencies to install separately. |
| `KIND` | `component` or `plugin`. |
| `PLUGIN_NAMES` | For traditional plugins, the names passed to `INSTALL PLUGIN`. |
| `CERTIFICATION` | `certified` when Marina staff reviewed and certified the build; otherwise `unverified`, including for catalogs that predate the field. |
| `FOUNDRY_BUILD` | `YES` when MariaDB Foundry compiled the build from source. |

A build is **compatible** when its architecture is `any` or the server's
architecture, and its `MYSQL_VERSION` is `any` or matches the running server
version on whole version components (`9.7` matches `9.7.2`, but not `9.70.1`).
Only compatible builds can be installed.

### Functions

All three functions require the `MARINA_ADMIN` dynamic privilege. They return a
message on success; on failure they raise an error and return `NULL`. The last
result is also kept in the `Marina_message` status variable.

| Function | Effect |
| --- | --- |
| `marina_install(name[@version] [, catalog])` | Download, verify, write, and load the component or plugin. |
| `marina_update(name[@version] [, catalog])` | Replace an installed library with the catalog's build. With a version, this can also downgrade. |
| `marina_uninstall(name [, catalog])` | Unload the component or plugin and remove its library. The catalog is not needed: the library is found from any catalog that lists `name`. When given, only a library installed from that catalog is removed. |

The `catalog` argument is needed only when more than one repository offers a
compatible build with the same name.

Without a version, each catalog offers its highest compatible
`PLUGIN_VERSION`. Append `@version` to the name to choose a specific build
instead, with or without a catalog. The version must match `PLUGIN_VERSION`
exactly (`1.2` does not match `1.2.0`). When several catalogs publish that
version, `marina.catalog_conflict` decides as usual; `NEWEST` then picks the
first configured catalog. `marina_install` does not replace an installed
version; use `marina_update` to move to another version, including an older
one. A later `marina_update` without a version moves to the newest build again.
`marina_uninstall` does not take a version.

```sql
SELECT marina_install('uuid_v7@1.2.0');
SELECT marina_update('uuid_v7@1.1.0', 'internal');
SELECT marina_install('uuid_v7', 'internal');
SELECT marina_update('uuid_v7', 'internal');
SELECT marina_uninstall('uuid_v7', 'internal');
```

The component also registers an internal `marina_component_action()` function
that performs the actual loading. Calling it directly from SQL is rejected.

### Privilege

| Privilege | Grants |
| --- | --- |
| `MARINA_ADMIN` | Calling the three functions and setting `marina.refresh`. |

### System variables

All variables are in the `marina` component namespace. Except `marina.refresh`
and `marina.catalog_conflict`,
they are read-only at runtime: set them in the option file under `[mysqld]`
(for example `marina.connect_timeout=30`) or with `SET PERSIST_ONLY`, and
restart.

| Variable | Default | Description |
| --- | --- | --- |
| `marina.auto_refresh` | `ON` | Refresh the catalogs when the component is loaded. |
| `marina.config_file` | empty | Read repositories from this file only, instead of the server's option files. |
| `marina.connect_timeout` | `10` | HTTPS connect timeout, in seconds (1-300). |
| `marina.transfer_timeout` | `120` | HTTPS transfer timeout, in seconds (1-3600). |
| `marina.refresh` | `OFF` | `SET GLOBAL marina.refresh = ON` refreshes the catalogs now. Requires `MARINA_ADMIN`. |
| `marina.catalog_conflict` | `NEWEST` | What `marina_install` and `marina_update` do when called without a catalog and the name (or the requested `name@version`) has a compatible build in more than one catalog. `ERROR` fails and lists the catalogs, `NEWEST` picks the highest `PLUGIN_VERSION` (the first configured catalog wins a tie), and `FIRST` picks the catalog whose `[marina:NAME]` section appears first in the option files. |

With `NEWEST`, any trusted catalog can take over a name by publishing a higher
version. Use `ERROR` or `FIRST` when catalogs from different publishers are
configured side by side, or pass the catalog explicitly.

### Status variables

| Variable | Description |
| --- | --- |
| `Marina_message` | Result of the last refresh or operation. |

## How operations work

**Refresh.** Every repository is fetched and verified with its own trusted
key: the catalog and its `.minisig` signature. All repositories must succeed
before the loaded catalog is replaced; if any one fails, the refresh fails,
the error names that repository, and the previous catalog is kept. This is
stricter than the MariaDB plugin, which skips a failing repository.

**Install.** The build is downloaded, its SHA-256 compared with the signed
catalog, the library extracted when the build is a `tar.gz` archive, and the
result written atomically to the plugin directory. It is then loaded with
`INSTALL COMPONENT`, or with `INSTALL PLUGIN` for each name in `plugin_names`.
If one of several plugins fails to load, the ones already installed are
uninstalled again, and the library and its metadata are removed so a later
retry starts clean. Marina records the installed version, checksum, and
catalog next to the library in `<soname>.marina.meta`. If a library with the
same name already exists without matching Marina metadata, installation stops
instead of overwriting it.

**Update.** Only libraries installed by Marina from the same catalog can be
updated. The new build is downloaded and verified while the current version
keeps running. The old library is then unloaded, moved aside to
`<soname>.marina.backup`, and replaced. If writing or loading the new version
fails, the previous library is restored and loaded again with the plugin names
it had before. If the failed new library cannot be unloaded, the backup is
kept for manual recovery. A library that was not loaded before the update stays
unloaded.

**Uninstall.** Only libraries installed by Marina from the same catalog can be
uninstalled. The component or plugins are unloaded if loaded, then the library
and its metadata file are removed.

The plugin's install and usage messages from the catalog are appended to the
result of `marina_install` and `marina_update`. Marina never manages
`component_marina.so`, `component_marina_agent.so`, `marina.so`, or
`marina_agent.so`.

## Security model

- Catalogs are trusted only through the locally configured Minisign public key
  of their repository; a catalog URL alone grants nothing.
- Trusted key files must be absolute paths to regular files owned by root and
  not group- or world-writable.
- Only HTTPS URLs are accepted for catalogs and downloads.
- Downloads must match the SHA-256 in the signed catalog. The checksum covers
  the complete downloaded file, including an archive.
- Archive members must be safe relative paths to a regular file; links, path
  traversal, duplicate members, and oversized entries are refused.
- Size limits: catalog 4 MiB and 4096 entries, signature 16 KiB, public key
  4 KiB, library 256 MiB.
- Installing, updating, uninstalling, and refreshing require `MARINA_ADMIN`.
- Update and uninstall refuse libraries Marina did not install, or that came
  from another catalog.

Anyone who can change the server's option files can choose which catalogs are
trusted, so keep them, and the directories holding the keys, root-owned and not
writable by the `mysql` user.

## Building from source

Traditional plugins are loaded through MySQL's server plugin API, so the
component must be built against the **exact MySQL source version** that runs
it. MySQL blocks `mysql/plugin.h` from component code; only the small,
version-matched loader in `marina_plugin_loader.cc` is compiled outside that
guard.

Build inside a MySQL source tree with its normal component build, or use the
standalone CMake mode:

```sh
cmake -S . -B build \
  -DMYSQL_SOURCE_DIR=/path/to/mysql-server \
  -DMYSQL_BUILD_DIR=/path/to/mysql-build
cmake --build build --target component_marina
```

Build dependencies: libcurl (7.61 or later), libarchive, and OpenSSL (1.1.1 or
later) development headers, plus RapidJSON from the MySQL source tree
(`extra/rapidjson`).

| CMake option | Default | Description |
| --- | --- | --- |
| `MYSQL_SOURCE_DIR` | empty | MySQL source tree matching the target server; must contain `sql/sql_plugin.h` and the component service headers. |
| `MYSQL_BUILD_DIR` | empty | Configured MySQL build tree, for generated headers such as `my_config.h` and `mysqld_error.h`. |
| `MYSQL_INCLUDE_DIR` | empty | Installed server development headers, as an alternative to `MYSQL_BUILD_DIR`. |
| `MARINA_BUILD_COMPONENT` | `ON` | Build the component itself. |

Inside a MySQL source tree these are set automatically.

## Testing

`tests/core_test.cc` exercises the catalog parser, archive extraction, and
repository configuration without a running server:

```sh
g++ -std=c++17 -I. -I/path/to/mysql-server/extra/rapidjson/include \
  tests/core_test.cc -o /tmp/marina_core_tests -lcurl -larchive -lcrypto -lpthread
/tmp/marina_core_tests
```

`tests/fixture_component.cc` is a minimal MySQL component used as an install
and update target when testing the loader against a real server.

`mysql-test/suite/marina` is an MTR suite that loads the component in a real
server and checks its registration (privilege, variables, status,
functions, and the `performance_schema` table), privilege enforcement, and
repository configuration errors. It needs no network access. Link it into a
MySQL tree of the same version and point the plugin directory at the built
library:

```sh
ln -s "$PWD/mysql-test/suite/marina" /path/to/mysql-server/mysql-test/suite/marina
mkdir -p /tmp/marina-plugins && cp build/component_marina.so /tmp/marina-plugins/
cd /path/to/mysql-build/mysql-test
perl mysql-test-run.pl --suite=marina --mysqld=--plugin-dir=/tmp/marina-plugins
```

## License

Copyright (c) 2026 MariaDB Foundation.

Licensed under the GNU General Public License, version 2 only
(`GPL-2.0-only`). See [LICENSE](LICENSE) for the full terms.
