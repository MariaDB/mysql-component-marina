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
catalog. The server never writes into its plugin directory itself:
`marina_tool` verifies each build's own signature and installs all of it (see
[The installer](#the-installer-marina_tool)).

Catalog entries can be either:

| Kind | Loaded with | Needs |
| --- | --- | --- |
| MySQL component (`kind: "component"`) | `INSTALL COMPONENT` (persistent) | the library only |
| traditional MySQL plugin (`kind: "plugin"`) | `INSTALL PLUGIN ... SONAME` | `plugin_names`: the comma-separated plugin names to install |

Catalogs are typically published by Marina Server,
but any HTTP or HTTPS location serving a signed `catalog.json` works (the
signature, not the transport, is what Marina trusts). The same catalog
can serve MariaDB and MySQL builds side by side.

> **Status:** early development (`0.3.0`). Only MySQL builds from a catalog are
> used; entries built for MariaDB are skipped, so they are never listed or
> installed and cannot make the rest of the catalog unusable.

## Quick start

1. **Install the component library.** The simplest way is the rpm or deb
   from the [releases](https://github.com/MariaDB/mysql-component-marina/releases)
   that matches your MySQL version and distribution, installed after the
   MySQL server: it installs `component_marina.so`, `marina_tool` and
   `/etc/my.cnf.d/marina.cnf`, and sets up `marina_tool_dir` as shown below.

   Otherwise, build it against the exact MySQL
   version you run (see [Building from source](#building-from-source)) and
   copy `component_marina.so` into the server's plugin directory:

   ```sql
   SELECT @@plugin_dir;
   ```


   Then install `marina_tool`, which writes into the plugin directory for it
   (see [The installer](#the-installer-marina_tool)):

   ```sh
   PLUGIN_DIR=/usr/lib64/mysql/plugin   # the value of @@plugin_dir
   sudo install -o root -g root -m 0755 component_marina.so "$PLUGIN_DIR/"
   sudo install -d -o mysql -g root -m 0700 "$PLUGIN_DIR/marina_tool_dir"
   sudo install -o root -g root -m 4755 marina_tool "$PLUGIN_DIR/marina_tool_dir/"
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
| `catalog_url` | yes | `http://` or `https://` URL of `catalog.json`. The signature is fetched from the same URL with `.minisig` appended. |
| `trusted_key_file` | yes, unless built in | Absolute path of the Minisign public key that must have signed this catalog. Without it, the catalog is verified with the MariaDB key built into Marina (see `MARINA_BUILTIN_KEY_FILE`). |
| `license_key_file` | no | Absolute path of the license key for this catalog's encrypted builds (see [Encrypted builds](#encrypted-builds)). |

The MariaDB catalog needs no key file, as its key (`keys/marina.pub`) is
built in. The packages ship it as `marina.cnf`, installed as
`/etc/my.cnf.d/marina.cnf` by the rpm and deb, and as `etc/my.cnf.d/marina.cnf`
in the tarball:

```ini
[marina:marina]
catalog_url=https://marina.mariadb.org/catalog.json
# no key required as it is built-in
```

Neither the MySQL RPM's `/etc/my.cnf` nor the deb's `/etc/mysql/my.cnf`
includes `/etc/my.cnf.d`, so Marina reads the `*.cnf` files of that directory
itself (see the list below): `marina.cnf` is found without changing the
server's configuration, along with any other `[marina:NAME]` sections in the
server's option files. As a fallback, `marina.config_file` can point at
`/etc/my.cnf.d/marina.cnf`, but then that file is the only one read: sections
anywhere else are ignored.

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
- otherwise `/etc/my.cnf`, `/etc/mysql/my.cnf`, the `*.cnf` files of
  `/etc/my.cnf.d` (in name order), the build's configured
  `my.cnf` location, `$MYSQL_HOME/my.cnf`, the `--defaults-extra-file`, and
  `~/.my.cnf` are read, when they exist. A file also reached through an
  `!includedir` is read again with the same values, which changes nothing.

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
URL and Minisign public key. On refresh, Marina reads those catalogs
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

#### Trust is decided locally

Every build carries a trust label set by its catalog's staff: `verified`,
`screened`, `community`, or `commercial`. A label is its publisher's
suggestion. It counts only as far as you, the administrator, trust the key
that signed the catalog:

- A configured catalog's labels count up to the trust of its
  `trusted_key_file`: `verified`, unless a `.trust` file next to it lowers it
  (see below). With `screened` in `/etc/mysql/catalog.trust`, next to
  `/etc/mysql/catalog.pub`, its `verified` builds count as `screened`.
- A federated catalog's labels count only when its own Minisign public key is
  in `marina.trusted_keys_dir` (default `/etc/mysql/marina/trusted.d`, the
  same folder `component_marina_agent` uses), up to the trust that key is
  given there. The key listed by the federating catalog proves that a
  federated build really comes from that catalog; it does not mean you accept
  that catalog's judgement of what is verified.

A build counts as the lower of its label and its key's trust, in the `TRUST`
column and when installing: a federated `verified` build whose key you don't
trust counts as `community`, and needs `@community`. Only the catalog that set
the label matters: for `community/lefred/partner`, partner's key is enough.
With `marina.federated_trust=NONE`, no federated catalog's labels count.

To accept partner's labels, install its public key next to the others, with
the same ownership rules as `trusted_key_file`, then refresh. A `<name>.trust`
file next to `<name>.pub`, containing `verified`, `screened`, or `community`,
sets how far the key is trusted; without one, it is trusted as `verified`:

```sh
sudo install -d -o root -g root -m 0755 /etc/mysql/marina/trusted.d
sudo install -o root -g root -m 0644 partner.pub /etc/mysql/marina/trusted.d/partner.pub
echo screened | sudo tee /etc/mysql/marina/trusted.d/partner.trust
```

A federated catalog whose key you have not installed has no builds
`marina_tool` will install, unless the key of the `[marina:NAME]` catalog
above it opts in: a second line `federated community` in that key's `.trust`
file lets every catalog it federates, at any depth, install its builds as
`community`, whatever their label, with the limits of a build below
`verified`. The tool then verifies the chain of signed catalogs from that key
down to the build's catalog itself. Install them with `@community`, as any
community build. For a section whose `trusted_key_file` is
`/etc/mysql/catalog.pub`:

```sh
printf 'verified\nfederated community\n' | sudo tee /etc/mysql/catalog.trust
```

```sql
SET GLOBAL marina.refresh = ON;
SELECT CATALOG, NAME, TRUST, DECLARED_TRUST FROM performance_schema.marina_catalog;
```

The directory is read at each refresh: every `*.pub` file in it counts, by its
key, whatever its name. A key file, or its `.trust` file, that is not
root-owned, or is group- or world-writable, is skipped and named in
`Marina_message`; so is a key whose `.trust` file holds anything else. The
MariaDB key built into Marina, if any, counts as installed there, as
`verified`.

#### Commercial builds

A `commercial` label always counts, whatever the key's trust or
`marina.federated_trust` says,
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

## The installer, `marina_tool`

`mysqld` must never be able to write into its plugin directory: anyone who
took control of the server, through SQL or a bug, could otherwise plant a
library that every later start would load. So the plugin directory stays owned
by root and read-only for the server's user, and the only part of the component
that writes there is `marina_tool`, a small executable started with
`posix_spawn()`, as MariaDB's `auth_pam` starts `auth_pam_tool`. It is the
same tool for all four Marina modules, MariaDB and MySQL; `tool/` is a copy of
[mariadb-plugin-marina](https://github.com/MariaDB/mariadb-plugin-marina)'s,
built with the component:

| Path | Owner and mode |
| --- | --- |
| `<plugin_dir>` | `root:root`, `0755` |
| `<plugin_dir>/marina_tool_dir` | the server's user (`mysql`), `0700`: no other user can run the tool |
| `<plugin_dir>/marina_tool_dir/marina_tool` | `root:root`, `4755` (set-user-ID root) |

The rpm's `%post` and the deb's `postinst` (`packaging/`) set these owners and
modes on every install and upgrade. If the `mysql` user does not exist yet,
they leave `marina_tool_dir` closed (`root`, `0700`) and the tool not
set-user-ID: install the MySQL server first, or afterwards run
`dpkg-reconfigure mysql-component-marina` or `dnf reinstall mysql-component-marina`.

The component downloads the build, checks its `sha256`, and decrypts it when
it is encrypted. It leaves the file and the build's `build_signature` from the
catalog in `marina_tool_dir`, and runs
`marina_tool install FILE KEY SIGNATURE --catalog=NAME`, with the key file of
the catalog that lists the build: the `trusted_key_file` of its
`[marina:NAME]` section, or the key of a federated catalog in
`marina.trusted_keys_dir`. The tool trusts nothing the server says:

- It reads the key only from a root-owned file under `/etc` (or, for a
  tarball install whose plugin directory is `<basedir>/lib/plugin`, under
  `<basedir>/etc`), in directories only root can change. A federated
  catalog's builds install with its key in `marina.trusted_keys_dir`, or,
  without it, as `community` through the signed catalogs that federate it,
  when the configured catalog's key has `federated community` in its `.trust`
  file (see [Trust is decided locally](#trust-is-decided-locally)).
- It verifies the build's signature, a statement of its name, version,
  soname, checksums, and suggested trust signed with the catalog's key, and
  the file's SHA-256 against it. A catalog published before builds were signed
  has no `build_signature`: its Marina Server must publish it again.
- It works out the build's trust itself: the trust the statement suggests, as
  far as the key's `.trust` file goes (see
  [Trust is decided locally](#trust-is-decided-locally)).
- It installs the whole build: a library, or every file of a `tar.gz` laid
  out like a tarball install of the server (`lib/plugin/`, `bin/`, `share/`,
  `etc/`, ...). A build below `verified` may install only in the plugin
  directory, `<basedir>/share/mysql/<name>/`, and `/etc/mysql/<name>/`, and no
  set-user-ID file. Links and special files are refused.
- It never replaces a file it did not install, keeps an existing
  configuration file and writes the new one as `<file>.marinanew`, and lists
  every file it installed in `<soname>.marina.files`, which uninstall removes,
  keeping a changed configuration file as `<file>.marinasave`.
- The plugin directory is the parent of the tool's own directory, and must be
  owned by root (or by the tool's own user, without set-user-ID) and closed to
  others.

[mariadb-plugin-marina's README](https://github.com/MariaDB/mariadb-plugin-marina#the-installer-marina_tool)
describes the layout and the rules in full.

With systemd, a unit that sets `ProtectSystem` makes `/usr` read-only for the server and the tool:
add `ReadWritePaths=<plugin_dir>`, and the other directories your builds install in, to it. A file system mounted `nosuid`, and a container with `no-new-privileges`,
ignore the set-user-ID bit: the tool then says it is not running as the owner
of the plugin directory. Under SELinux or AppArmor, the server's policy must
let the tool write the plugin directory.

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
| `TRUST` | `verified`, `screened`, `community`, or `commercial`: the build's trust label as it counts on this server: no higher than the local trust of the key that signed its catalog, and `community` for a federated catalog whose key is not in `marina.trusted_keys_dir`. `commercial` always counts. See [Trust is decided locally](#trust-is-decided-locally). |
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
| `marina.connect_timeout` | `10` | HTTP(S) connect timeout, in seconds (1-300). |
| `marina.transfer_timeout` | `120` | HTTP(S) transfer timeout, in seconds (1-3600). |
| `marina.refresh` | `OFF` | `SET GLOBAL marina.refresh = ON` refreshes the catalogs now. Requires `MARINA_ADMIN`. |
| `marina.catalog_conflict` | `NEWEST` | What `marina_install` and `marina_update` do when called without a catalog and the name (or the requested `name@version`) has a compatible build in more than one catalog. `ERROR` fails and lists the catalogs, `NEWEST` picks the highest `PLUGIN_VERSION` (the first configured catalog wins a tie), and `FIRST` picks the catalog whose `[marina:NAME]` section appears first in the option files. |
| `marina.federated_trust` | `LOCAL_KEYS` | Whose trust labels federated catalogs keep: `LOCAL_KEYS` as far as the local trust of the catalog's key in `marina.trusted_keys_dir` goes, `NONE` never. A label not kept counts as `community`. Takes effect at once. Setting it requires `MARINA_ADMIN` as well as `SYSTEM_VARIABLES_ADMIN` (or `SUPER`). |
| `marina.trusted_keys_dir` | `/etc/mysql/marina/trusted.d` | Directory of Minisign public keys (`*.pub`, root-owned), each trusted as its `.trust` file says (`verified` without one), whose federated catalogs keep their trust labels that far under `LOCAL_KEYS`. Read at each refresh. Empty means none. |
| `marina.download_tracking` | `ON` | Identify this server to the catalogs that announce a download tracker, and report each install and update to them; see [Download tracking](#download-tracking). `OFF` sends nothing. Takes effect at once. |
| `marina.license_dir` | `/etc/mysql/marina/license.d` | Directory of license keys for encrypted builds, one `<key_id>.key` file each (root-owned, closed to other users). Read at each install or update. Read-only. |

With `NEWEST`, any trusted catalog can take over a name by publishing a higher
version. Use `ERROR` or `FIRST` when catalogs from different publishers are
configured side by side, or pass the catalog explicitly.

### Status variables

| Variable | Description |
| --- | --- |
| `Marina_message` | Result of the last refresh or operation. |

## Download tracking

A catalog can ask to count its installs: its signed catalog then names a
`download_tracker`. Only such a catalog gets anything; the others never see
more than an anonymous download.

- **At each refresh,** the request for that catalog's `catalog.json` carries
  the server's identity in `Marina-*` headers: `@@server_uuid`, the flavor, the
  server version (`9.7.0`), the operating system, the architecture
  and the module's version. The first refresh after a catalog announces a
  tracker is still anonymous. The hostname is never sent.
- **After each install and update** that succeeds, the module posts a report
  to the tracker of the catalog the build came from: the operation, the
  build (name, version, library, SHA-256), the version it replaced, and the
  same identity. A reinstall is reported too.

A report never changes the result of the install: it is sent in the
background (2 s to connect, 5 s in all, no redirect, no retry), and a
failure is a warning in the error log. The tracker also sees the address the
requests come from.

### Privacy

What a tracker learns is about the database server, not about its users:
the component never sends a hostname, a user name, a schema, or any data from
the database. But the server's ID (`@@server_uuid`) identifies the machine, and the
address the requests come from can identify a person or an organization:
in some jurisdictions (the GDPR in the European Union, for example), both
are personal data.

The tracker belongs to the catalog's owner, who decides what it keeps. When
it is Marina Server's `downloads` module:

| Data | Contents | Kept |
|---|---|---|
| Install counters | one count per plugin, version, flavor, server version, operating system, architecture and operation: no server ID, no address | forever |
| Reports | each install and update: the build, the server's ID and details, and the address | 3 years, then deleted |
| Servers | each server seen: its ID, latest details and address, first and last seen | 3 years after it was last seen, then deleted |

Visitors of the catalog see only each plugin's total installs; the details
are for the catalog's staff.

To send nothing, turn it off with `marina.download_tracking=OFF`: the component then sends neither the headers nor
the reports, to any catalog. The protocol is in Marina Server's *Catalog
protocol* page.

## How operations work

**Refresh.** Every repository is fetched and verified with its own trusted
key: the catalog and its `.minisig` signature. All repositories must succeed
before the loaded catalog is replaced; if any one fails, the refresh fails,
the error names that repository, and the previous catalog is kept. This is
stricter than the MariaDB plugin, which skips a failing repository.

**Install.** The build is downloaded, its SHA-256 compared with the signed
catalog, and decrypted when it is encrypted. `marina_tool` verifies its
`build_signature` and installs it, all of a `tar.gz` with Marina's layout. It
is then loaded with
`INSTALL COMPONENT`, or with `INSTALL PLUGIN` for each name in `plugin_names`.
If one of several plugins fails to load, the ones already installed are
uninstalled again, and the library and its metadata are removed so a later
retry starts clean. Marina records the installed version, checksum, and
catalog in `<soname>.marina.meta`, and the build's files in
`<soname>.marina.files`. If a file of the build already exists and Marina did
not install it, installation stops instead of overwriting it.

**Update.** Only libraries installed by Marina from the same catalog can be
updated. The new build is downloaded and verified while the current version
keeps running. The old library is then unloaded, its files moved aside as
`<file>.marina.backup`, and the new build installed; configuration files are
kept, a new one written as `<file>.marinanew`. If writing or loading the new
version fails, the previous files are restored and the library loaded again
with the plugin names it had before. If the failed new library cannot be unloaded, the backup is
kept for manual recovery. A library that was not loaded before the update stays
unloaded.

**Uninstall.** Only libraries installed by Marina from the same catalog can be
uninstalled. The component or plugins are unloaded if loaded, then the files
its install listed and its metadata are removed; a configuration file you
changed is kept as `<file>.marinasave`.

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
  catalogs it federates. Their trust labels are a separate matter: they count
  only when the federated catalog's own key is in `marina.trusted_keys_dir`,
  which only root can change.
- Trust is decided locally: a label counts only up to the trust root gives the
  key that signed it, and `marina_tool` works it out again, from the build's
  own signature, before writing. Only a `verified` build may install outside
  the plugin directory and the plugin's own `share` and `etc` directories, or
  install a set-user-ID file.
- Catalogs, signatures, and downloads may use `http://` or `https://`: they
  are verified by signature and SHA-256, not by the transport.
- Downloads must match the SHA-256 in the signed catalog. The checksum covers
  the complete downloaded file, including an archive.
- Archive members must be safe relative paths to regular files or
  directories; links, special files, path traversal, and duplicate members are
  refused.
- Size limits: catalog 32 MiB and 32768 entries, signature 16 KiB, public key
  4 KiB, download 256 MiB, archive 1 GiB once extracted.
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
| `MARINA_BUILTIN_KEY_FILE` | `keys/marina.pub` | A Minisign public key file built into the component and `marina_tool` as the MariaDB catalog key: a `[marina:NAME]` section without `trusted_key_file` is verified with it, and it counts as a `verified` key in `marina.trusted_keys_dir`. |

Inside a MySQL source tree these are set automatically.

## Testing

`tests/core_test.cc` exercises the catalog parser, repository configuration,
and the install lifecycle (with a stand-in for `marina_tool`) without a
running server:

```sh
g++ -std=c++17 -I. -I/path/to/mysql-server/extra/rapidjson/include \
  tests/core_test.cc -o /tmp/marina_core_tests -lcurl -lcrypto -lpthread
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
