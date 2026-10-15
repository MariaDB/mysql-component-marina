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
   SELECT marina_install('uuid_v7');            -- a verified build
   SELECT marina_install('uuid_v7@community');  -- any label
   ```

## Configuring repositories

Each repository is a `[marina:NAME]` section, in the same format as the
MariaDB plugin. `NAME` becomes the value of the `CATALOG` column and the
optional repository argument of the SQL functions.

| Option | Required | Meaning |
| --- | --- | --- |
| `catalog_url` | yes | HTTPS URL of `catalog.json`. The signature is fetched from the same URL with `.minisig` appended. |
| `trusted_key_file` | yes | Absolute path of the Minisign public key that must have signed this catalog. |
| `license_key_file` | no | Absolute path of the license key for this catalog's encrypted builds (see [Encrypted builds](#encrypted-builds)). |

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

### Federated catalogs

A signed catalog can list other catalogs in a `federation` list, each with its
HTTPS URL and Minisign public key. On refresh, Marina reads those catalogs
live, from their own URLs, and verifies each one with the key that the listing
catalog signed. No key file is configured for them. Their builds appear in the
catalog `<name>/<member>`: with `[marina:community]` configured and
`community` federating `lefred`, lefred's plugins are in `community/lefred`.
Federated catalogs can federate others in turn (`community/lefred/x`), up to
three levels and 32 catalogs below one configured catalog; a catalog already on
the path is not followed again.

A catalog name selects that catalog only, not the catalogs it federates:
`marina_install('vmstat', 'community')` considers only `community`'s own builds,
and `marina_install('vmstat', 'community/lefred')` only lefred's. Without a
catalog, every catalog is considered (`marina.catalog_conflict` decides between them).
A name matching the end of exactly one federated catalog (`lefred`, or
`lefred/x`) stands for it; when it matches several, the error lists them.

When a federated catalog cannot be downloaded or fails verification, the refresh
still succeeds: its builds from the previous refresh are kept and the message
says which catalog could not be read. A failure of a configured catalog behaves
as before.

```sql
SELECT marina_install('vmstat', 'community/lefred');
SELECT marina_install('vmstat@1.2', 'lefred');
```

#### Trust labels of federated catalogs

Every build carries a trust label set by its catalog's staff: `verified`,
`screened`, `community`, or `commercial`. The key listed by the federating catalog proves
that a federated build really comes from that catalog; it does not mean you
accept that catalog's judgement of what is verified. `marina.federated_trust`
decides:

| Value | A federated catalog's labels are kept... |
| --- | --- |
| `LOCAL_KEYS` (default) | ...when its Minisign public key is also in `marina.trusted_keys_dir` (default `/etc/mysql/marina/trusted.d`, the same folder `component_marina_agent` uses). |
| `ALL` | ...always. |
| `NONE` | ...never. |

A build whose label is not kept counts as `community`, in the `TRUST` column
and when installing: a federated `verified` build whose key you don't trust
needs `@community`. The labels of the catalogs you configure
always count. Only the catalog that set the label matters: for
`community/lefred/partner`, partner's key is enough.

To accept partner's labels, install its public key next to the others, with
the same ownership rules as `trusted_key_file`, then refresh:

```sh
sudo install -d -o root -g root -m 0755 /etc/mysql/marina/trusted.d
sudo install -o root -g root -m 0644 partner.pub /etc/mysql/marina/trusted.d/partner.pub
```

```sql
SET GLOBAL marina.refresh = ON;
SELECT CATALOG, NAME, TRUST, DECLARED_TRUST FROM performance_schema.marina_catalog;
```

The directory is read at each refresh: every `*.pub` file in it counts, by its
key, whatever its name. A key file that is not root-owned, or is group- or
world-writable, is skipped and named in `Marina_message`.

#### Commercial builds

A `commercial` label always counts, whatever `marina.federated_trust` says,
and limits who can install the build: only servers where the public key of
its catalog is present. A configured catalog's key always is (its
`trusted_key_file`); a federated catalog's key must be in
`marina.trusted_keys_dir`. Without it, `marina_install` and `marina_update`
fail:

```text
'disks' is commercial: the public key of catalog 'community/lefred/partner' is not present in /etc/mysql/marina/trusted.d
```

The vendor gives its customers that key; install it as shown above, then
refresh. The key is not a secret, though: the federating catalog lists it,
so anyone who looks it up can install it. It makes installing a commercial
build a deliberate choice, not a licence check. A name without a label
accepts commercial builds; `@verified` and `@screened` never pick one.

#### Encrypted builds

A vendor can also encrypt a commercial build (`encryption`, `key_id` and
`plain_sha256` in its catalog entry). Installing or updating it then needs the
vendor's license key: a file of 64 hexadecimal digits, root-owned and closed
to other users (mode `0640` or stricter). The module looks for it in the
catalog's `license_key_file`, then as `<key_id>.key` in `marina.license_dir`:

```bash
install -o root -g mysql -m 0640 disks.key /etc/mysql/marina/license.d/da19e532a98f8a52.key
```

The module checks the encrypted file's `sha256`, decrypts it in memory with
AES-256-GCM, which rejects a wrong key or a modified file, checks
`plain_sha256`, and installs the plugin as usual. Without the key:

```text
License key da19e532a98f8a52 of 'disks' is not present: add /etc/mysql/marina/license.d/da19e532a98f8a52.key
```

A federated catalog has no `[marina:NAME]` section, so its keys go in
`marina.license_dir`. The key is never an SQL argument, so it stays out of the logs. See
[Encrypted commercial plugins](https://github.com/MariaDB/marina-server/blob/main/docs/encrypted-plugins.md) for the vendor side and the file format.

## SQL reference

### `performance_schema.marina_catalog`

One row per MySQL build in the loaded catalogs. The table is read-only and each
query reads a consistent snapshot of the catalog.

| Column | Description |
| --- | --- |
| `CATALOG` | Repository (`[marina:NAME]`) the build comes from. |
| `ORIGIN` | For a build this catalog copied from another Marina catalog through a Proxy or Cherry pick source: the source's name and the origin's URL, as `partner (https://partner.example/)`. Empty for the catalog's own builds. |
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
| `INSTALLED_BUILD` | `YES` on the one entry Marina installed the library from: same catalog, version, and SHA-256. Entries that share the library file show `INSTALLED` = `YES` but `NO` here. Always `NO` for a library Marina did not install. |
| `PLUGIN_TYPES` | For loaded traditional plugins, the types the server reports; otherwise the catalog's types (e.g. `FUNCTION` for a component registering SQL functions). `COMPONENT` when the catalog gives none for a component. |
| `LICENSE`, `MATURITY` | From the loaded library when available, otherwise from the catalog. |
| `DESCRIPTION` | Catalog description. |
| `DEPENDENCIES` | Runtime dependencies to install separately. A catalog component or plugin named here must be loaded first (see [Dependencies](#how-operations-work)). |
| `KIND` | `component` or `plugin`. |
| `PLUGIN_NAMES` | For traditional plugins, the names passed to `INSTALL PLUGIN`. |
| `TRUST` | `verified`, `screened`, `community`, or `commercial`: the build's trust label as it counts on this server. A federated catalog's label counts only as `marina.federated_trust` allows; otherwise this is `community`. `commercial` always counts. See [Trust labels of federated catalogs](#trust-labels-of-federated-catalogs). |
| `DECLARED_TRUST` | The label the build's own catalog gives: `verified` (staff reviewed the code and tested the build), `screened` (automated checks passed), `community` (no review, and the default), or `commercial` (installs only where the catalog's key is present; see [Commercial builds](#commercial-builds)). Catalogs that predate the field say `certification`: `certified` reads as `verified`, anything else as `community`. |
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
| `marina_install(name[@version][@label] [, catalog])` | Download, verify, write, and load the component or plugin. Only a `verified` (or `commercial`) build, unless a label says otherwise. |
| `marina_update(name[@version][@label] [, catalog])` | Replace an installed library with the catalog's build. With a version, this can also downgrade. Same labels as `marina_install`. |
| `marina_uninstall(name [, catalog])` | Unload the component or plugin and remove its library. The catalog is not needed: the library is found from any catalog that lists `name`. When given, only a library installed from that catalog is removed. |

The `catalog` argument is needed only when more than one repository offers a
compatible build with the same name. It can name a federated catalog, as in
`community/lefred` (see [Federated catalogs](#federated-catalogs)). Without a
catalog, `marina_update` stays in the catalog the plugin was installed from.

Without a version, each catalog offers its highest compatible
`PLUGIN_VERSION`. Append `@version` to the name to choose a specific build
instead, with or without a catalog. The version must match `PLUGIN_VERSION`
exactly (`1.2` does not match `1.2.0`). When several catalogs publish that
version, `marina.catalog_conflict` decides as usual; `NEWEST` then picks the
first configured catalog. `marina_install` does not replace an installed
version; use `marina_update` to move to another version, including an older
one. A later `marina_update` without a version moves to the newest build again.
`marina_uninstall` does not take a version.

By default `marina_install` and `marina_update` accept only builds whose
`TRUST` is `verified`, or `commercial`, so a build nobody reviewed is never
installed by accident. A trust label at the end of the name changes that:

| Label | Accepts |
| --- | --- |
| none | `verified` and `commercial` |
| `@verified` | `verified` only (`@certified` is the older spelling) |
| `@screened` | `screened` and `verified` |
| `@community` | any label |

The label comes after the version when both are given: `uuid_v7@1.2.0@community`.
Without a version, the highest compatible build that the label accepts is
chosen. When no build of the plugin qualifies, the call fails with
`No build of 'uuid_v7' is verified: add @community to the name to accept any label`;
when some do but none is compatible (or none is in the given catalog), it says
so. With a version, a build below the label fails with
`'uuid_v7' 1.2.0 is community, not verified: use 'uuid_v7@1.2.0@community' to install it`.
An update asks again: a plugin installed with `@community` is updated with
`marina_update('uuid_v7@community')`.

```sql
SELECT marina_install('uuid_v7');
SELECT marina_install('uuid_v7@screened');
SELECT marina_install('uuid_v7@community');
SELECT marina_install('uuid_v7@1.2.0@community');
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
| `MARINA_ADMIN` | Calling the three functions, and setting `marina.refresh` and `marina.federated_trust`. |

### System variables

All variables are in the `marina` component namespace. Except `marina.refresh`,
`marina.refresh_interval`, `marina.catalog_conflict`, and
`marina.federated_trust`, they are read-only at runtime: set them in the option file under `[mysqld]`
(for example `marina.connect_timeout=30`) or with `SET PERSIST_ONLY`, and
restart.

| Variable | Default | Description |
| --- | --- | --- |
| `marina.auto_refresh` | `ON` | Refresh the catalogs when the component is loaded. |
| `marina.refresh_interval` | `0` | Also refresh the catalogs in the background every this many seconds, counted from the previous automatic refresh. `0` turns it off; values from 1 to 59 count as 60. Takes effect at once when changed. Like `marina.refresh`, a failed refresh keeps the previous catalog and reports the error in the status message. |
| `marina.config_file` | empty | Read repositories from this file only, instead of the server's option files. |
| `marina.connect_timeout` | `10` | HTTPS connect timeout, in seconds (1-300). |
| `marina.transfer_timeout` | `120` | HTTPS transfer timeout, in seconds (1-3600). |
| `marina.refresh` | `OFF` | `SET GLOBAL marina.refresh = ON` refreshes the catalogs now. Requires `MARINA_ADMIN`. |
| `marina.catalog_conflict` | `NEWEST` | What `marina_install` and `marina_update` do when called without a catalog and the name (or the requested `name@version`) has a compatible build in more than one catalog. `ERROR` fails and lists the catalogs, `NEWEST` picks the highest `PLUGIN_VERSION` (the first configured catalog wins a tie), and `FIRST` picks the catalog whose `[marina:NAME]` section appears first in the option files. |
| `marina.federated_trust` | `LOCAL_KEYS` | Whose trust labels federated catalogs keep: `LOCAL_KEYS` when the catalog's key is in `marina.trusted_keys_dir`, `ALL` always, `NONE` never. A label not kept counts as `community`. Takes effect at once. Setting it requires `MARINA_ADMIN` as well as `SYSTEM_VARIABLES_ADMIN` (or `SUPER`). |
| `marina.trusted_keys_dir` | `/etc/mysql/marina/trusted.d` | Directory of Minisign public keys (`*.pub`, root-owned) whose federated catalogs keep their trust labels under `LOCAL_KEYS`. Read at each refresh. Empty means none. |
| `marina.license_dir` | `/etc/mysql/marina/license.d` | Directory of license keys for encrypted builds, one `<key_id>.key` file each (root-owned, closed to other users). Read at each install or update. Read-only. |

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

**Dependencies.** `marina_install` and `marina_update` refuse a build while a
catalog plugin named in its `DEPENDENCIES` is not loaded, or is loaded in a
version that doesn't match, before anything is downloaded, for example
`profiler_memory requires profiler, which is not installed: install profiler
first` or `profiler_new requires profiler>0.1.0, but profiler 0.1.0 is
installed: update profiler first`. Marina does not install dependencies
itself. The comma-separated items of `DEPENDENCIES` that are plugin names
count, each with an optional constraint: `profiler`, `profiler>0.1.0`,
`profiler>=0.1.0`, `profiler<2.1.0`, `profiler<=2.1.0`, or `profiler=0.1.0`.
Repeat a name for a range (`profiler>=0.1.0, profiler<2.0`). The version
checked is the one Marina recorded at install, else the loaded library's.
Other text, such as `libcurl 7.68 or later`, and names no catalog lists, such
as a component the server ships, are not checked. `marina_uninstall` is
refused while a loaded plugin requires the one being removed.

The plugin's install and usage messages from the catalog are appended to the
result of `marina_install` and `marina_update`. Marina never manages
`component_marina.so`, `component_marina_agent.so`, `marina.so`, or
`marina_agent.so`.

## Security model

- Catalogs are trusted only through the locally configured Minisign public key
  of their repository; a catalog URL alone grants nothing.
- Trusted key files must be absolute paths to regular files owned by root and
  not group- or world-writable.
- A federated catalog is trusted only through the public key listed by the
  signed catalog that federates it, so trusting a catalog also trusts the
  catalogs it federates. Their trust labels are a separate matter: by default
  they count only when the federated catalog's own key is in
  `marina.trusted_keys_dir`, which only root can change.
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
