<p align="center"><img src="docs/assets/chargewire-odbc-banner.svg" alt="Chargewire ODBC" width="800"></p>
<p align="center">
<a href="https://github.com/gizmodata/chargewire-odbc/actions/workflows/ci.yml"><img src="https://github.com/gizmodata/chargewire-odbc/actions/workflows/ci.yml/badge.svg" alt="Build and tests"></a>
<a href="https://github.com/gizmodata/chargewire-odbc/releases/latest"><img src="https://img.shields.io/github/v/release/gizmodata/chargewire-odbc" alt="Release"></a>
<a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache%202.0-brightgreen.svg" alt="Apache 2.0"></a>
</p>

The generic **Chargewire ODBC driver** connects ODBC applications to any compatible
[Chargewire](https://github.com/gizmodata/chargewire) server over HTTP/HTTPS, using the
native C++ client and Apache Arrow IPC. It has no Flight SQL, gRPC or protobuf transport.

It retains the [GizmoSQL ODBC driver's](https://github.com/gizmodata/gizmosql-odbc-driver)
ODBC compatibility layer and regression suites. Product drivers build this code and
supply only their branding, URI translation and session initialization hooks.
[Hardcharger ODBC](https://github.com/gizmodata/hardcharger-odbc-driver) is one such wrapper.

## Install

On macOS 15+ (Apple Silicon), install and register the driver with
`brew install gizmodata/tap/chargewire-odbc`.

Or download a package from [Releases](https://github.com/gizmodata/chargewire-odbc/releases/latest).

| Platform | Package |
|---|---|
| Windows x64 | `Chargewire-ODBC-Driver-x64.msi`, signed DLL and ZIP |
| macOS 15+ (Apple Silicon) | `chargewire-odbc-macos-arm64.tar.gz` |
| Linux x64 | `chargewire-odbc-linux-amd64.tar.gz` |
| Linux ARM64 | `chargewire-odbc-linux-arm64.tar.gz` |

The Windows MSI installs and registers **Chargewire ODBC Driver**. Both DLL and MSI are
signed with GizmoData's EV code-signing certificate, SHA-256 and an RFC 3161 timestamp.
Publication requires Authenticode Valid, `signtool verify /pa`, installation and live tests
through the installed signed driver.

On macOS install unixODBC (`brew install unixodbc`). Linux requires unixODBC and
glibc 2.39 or later (Ubuntu 24.04 or equivalent). Extract the archive into a permanent
directory, then register the library in `odbcinst.ini` (`odbcinst -j` shows its location):

```ini
[Chargewire ODBC Driver]
Description = Chargewire ODBC Driver
Driver = /absolute/path/lib/libchargewire-odbc.dylib
```

Use `libchargewire-odbc.so` on Linux. Arrow, Chargewire, Boost and OpenSSL are linked
statically; unixODBC's installer library and the platform C/C++ runtime are system dependencies.

## Upgrading from 1.0

Chargewire is the protocol's new name, and the driver now registers as
**Chargewire ODBC Driver**. Edit every DSN and connection string that names the driver by
its earlier registered name: change `Driver=` to `Chargewire ODBC Driver` (or the new
library path). Nothing else needs to change. Connection URIs and mount paths written for
1.0 keep working, and the driver also connects to servers that haven't been upgraded to
Chargewire yet, finding out which protocol spelling a server speaks on its first request.

## Connect

```python
import pyodbc

with pyodbc.connect(
    "Driver={Chargewire ODBC Driver};"
    "uri=chargewire://localhost:31337?tls=false;"
    "uid=hardcharger;pwd=change-me;",
    autocommit=True,
) as connection:
    print(connection.execute("SELECT CAST(? AS VARCHAR), 42", "hello").fetchone())
```

| URI | Meaning |
|---|---|
| `chargewire://host` | HTTPS, port 443, base path `/chargewire` |
| `chargewire://host:31337?tls=false` | Explicit plain HTTP |
| `https://host:port/custom/chargewire` | HTTPS at a custom protocol mount |
| `http://host:port` | Plain HTTP, default port 80 |

TLS is on by default and never falls back to plaintext. Credentials belong in ODBC
properties, never the URI. Only `chargewire://` accepts the `tls` query parameter; unknown or
duplicate parameters, fragments and invalid ports are refused without echoing credentials.
IPv6 addresses use brackets. Explicit ODBC properties override URI values.
The generic driver refuses product schemes; use the Hardcharger wrapper for `hardcharger://`.

ODBC host/port connection strings and DSNs are supported too:

```ini
[Chargewire]
Driver = Chargewire ODBC Driver
uri = chargewire://db.example.com:31337
uid = your-username
pwd = your-password
```

## Read-only connections

Set `ReadOnly=true` in the connection string, or set `SQL_ATTR_ACCESS_MODE` to
`SQL_MODE_READ_ONLY` before connecting. This driver requires server enforcement and
confirmation. An older server without read-only sessions returns an error; ordinary
connections to that server continue to work.

```python
import pyodbc

with pyodbc.connect(
    "Driver={Chargewire ODBC Driver};"
    "uri=chargewire://localhost:31337?tls=false;"
    "uid=hardcharger;pwd=change-me;ReadOnly=true;",
    autocommit=True,
) as connection:
    print(connection.execute("SELECT 42").fetchval())
```

`connection.set_attr(pyodbc.SQL_ATTR_ACCESS_MODE, 1)` (`SQL_MODE_READ_ONLY`) also
requests read-only on an existing connection. Commit or roll back an active transaction
first. The restriction is one-way, including before a lazy connection opens its server
session: switching back to `SQL_MODE_READ_WRITE` fails. Open a new connection when you
need writes. An unconfirmed transition closes the connection; an explicit server refusal
returns an error without claiming the restriction succeeded.

Connecting to a stopped server still defers sign-in and session creation. The first work
confirms read-only before running, and `SQLGetConnectAttr(SQL_ATTR_ACCESS_MODE)` also forces
confirmation when read-only was requested. Checking the default read-write mode on a lazy
connection starts nothing. This driver never replaces a lost session: reconnect explicitly
with the same read-only setting. Read-only restricts SQL writes; it is not a sandbox for
administrator-installed extension code or a replacement for access control.

## Options

Property names are case insensitive. Standard ODBC braces and doubled closing braces
escape values containing semicolons or braces.

| Property | Default | Meaning |
|---|---|---|
| `ReadOnly` | `false` | Require an enforced read-only session; cannot be turned off once requested |
| `uri` | | `chargewire://`, `https://` or `http://` connection URI |
| `host`, `port` | `localhost`, `443` | Connection address when no URI supplies one |
| `uid` / `user` / `user id`, `pwd` / `password` | | Password credentials |
| `authType` | `basic` | `basic`/`password`, `token`/`access_token`, `token_exchange`, `external`, `client_certificate`/`mtls` |
| `token` | | Bearer access token, or IdP subject token for `token_exchange` |
| `useEncryption` | `true` | HTTPS; set `false` explicitly for HTTP |
| `trustedCerts` | system trust | PEM CA bundle path |
| `disableCertificateVerification` | `false` | Development-only verification bypass |
| `clientCertificate`, `clientKey` | | PEM mutual-TLS certificate and key |
| `basePath` | `/chargewire` | Protocol mount path |
| `defaultCatalog`, `defaultSchema` | server defaults | Initial session catalog and schema |
| `queryTag` | | JSON object sent as Chargewire's query tag |
| `oauthTimeoutSeconds`, `oauthBrowser` | `300`, system browser | Browser sign-in deadline and browser executable (`none` prints the URL) |
| `ResumeTimeout` | `600` | Seconds to keep retrying while a stopped server starts again (it answers `server_resuming`); `0` turns the retry off |
| `LoginTimeout` | `30` | Seconds to wait for the server to answer while connecting; `0` waits without a limit. Wins over `SQL_ATTR_LOGIN_TIMEOUT` |
| `StringColumnLength` | `1024` fallback | Variable-length column size |
| `UseWideChar` | `true` Windows; `false` Unix | Report strings as wide ODBC types |

Browser and certificate sign-in require the corresponding server capabilities. Password
and certificate credentials renew through the native client; external access tokens and
browser sign-ins need fresh credentials when they expire. `SQL_ATTR_QUERY_TIMEOUT` sets the
server statement timeout.

The login timeout ends the wait for a server that can't be reached, or that takes the connection
and never answers: `LoginTimeout` in the connection string or DSN, otherwise
`SQL_ATTR_LOGIN_TIMEOUT` when the application sets it, otherwise 30 seconds. `0` means no limit.
It covers the connection, the TLS handshake and the server's first answer. After that answer, each
try of a sign-in or of opening the session gets this long too, and at least 120 seconds, since a server
may be resuming or busy. The waits between tries for a resuming server (`ResumeTimeout`), a browser
sign-in (`oauthTimeoutSeconds`) and statements have limits of their own. When a host name has several
addresses, one that doesn't answer leaves time for the next: each of them costs up to one second for
every new connection to the server, and a login makes three (the first answer, the sign-in and the
session), so with dead addresses a login can take longer than `LoginTimeout` in all. Looking the host name up is not covered:
the system's resolver can't be interrupted, and a name server that doesn't answer can take some
seconds more (on Linux, `options timeout` and `attempts` in `/etc/resolv.conf` set how many).

A connection option the driver doesn't know is ignored with a warning: the connection succeeds with
`SQL_SUCCESS_WITH_INFO` and SQLSTATE `01S00`. The warning names the option when it is close to one there
is, with that one; otherwise it doesn't, since the rest of a password with a `;` in it looks like an
option too. Put a value that contains `;` or other special characters in braces: `pwd={a;b}`. The
keywords ODBC driver managers, Excel and OLE DB add for themselves (`DSN`, `APP`, `WSID`,
`Trusted_Connection` and the like) are ignored silently.

**A server that was stopped and is starting again** (for example a cluster that a hosting
service stopped while idle and wakes on the first sign-in) answers `server_resuming` until it
serves. The driver then waits the time the server asks for (3 s if it names none, at least 1 s, at most 60 s)
and sends the same request again, the sign-in included, for up to `ResumeTimeout` seconds, so
`SQLConnect`/`SQLDriverConnect` simply takes longer while the server starts. If the server is
still resuming when `ResumeTimeout` runs out (or at once with `ResumeTimeout=0`), the call fails
with SQLSTATE `HYT01` and the server's message ("the server is resuming; retry after N s"). `SQLCancel` interrupts execution or fetch through Chargewire.

Prepared parameters, row binding, `SQLGetData`, catalog/schema/table/column/type discovery,
primary and foreign keys, commit and rollback are supported. pyodbc defaults to autocommit
off: commit or roll back explicitly. Changing autocommit off to on commits; disconnect rolls back.

The driver does not replace a session the server ended or no longer has (an idle session
evicted, a server restart, an administrator's `KILL SESSION`, or a transaction left idle past
the server's idle-in-transaction timeout). The statement fails, the connection reports
`SQL_ATTR_CONNECTION_DEAD`, and the application reconnects. A transaction the server rolled
back for idling fails with SQLSTATE `40000`; a lost session otherwise reports `08S01`.

## Build, tests and product wrappers

See [BUILDING.md](docs/BUILDING.md), [test parity](docs/test-parity.md) and
[RELEASING.md](RELEASING.md). The inherited suites and required read-only cases run against Hardcharger 2.13.0 on all
four platforms, over HTTP and verified TLS. Before that server release is published,
CI uses only the current main commit's successful server workflow artifacts, checks
version/commit provenance and archive checksums, and labels them as an unpublished
candidate. Once published, CI downloads the release and verifies its checksums and version.

Product wrappers pin this repository as a submodule, set `CHARGEWIRE_ODBC_PROFILE_SOURCE`,
`CHARGEWIRE_ODBC_LIBRARY_NAME` and `CHARGEWIRE_ODBC_PRODUCT_NAME`, then `add_subdirectory` it.
The profile implements `GetDriverProfile`, `TranslateProductUri` and
`InitializeProductSession` from [driver_profile.h](chargewire/driver_profile.h).
A profile may also set `default_port_for_host`, which picks the default port for a `host`
given without a `port` (otherwise every host gets the profile's `default_port`), and
`uri_scheme`, the scheme error messages tell people to use.
`CHARGEWIRE_ODBC_PROFILE_TEST_SOURCES` adds wrapper tests to the same unit binary.
The reusable CI workflow runs the same core suites, optional wrapper suites, packaging,
signing and release gates. Wrappers ship one self-contained library, without a separate
generic-driver installation or a second copy of the ODBC implementation.

## License

Apache-2.0; see [LICENSE](LICENSE) and [NOTICE](NOTICE). The ODBC layer derives from Dremio
and GizmoData's GizmoSQL driver. Binary packages include complete dependency licenses.
Native dependencies are pinned: Chargewire (the `third_party/chargewire` submodule commit), Arrow 26.0.0, Boost 1.92.0 (Unix),
spdlog 1.17.0 and GoogleTest 1.14.0; Windows uses the pinned vcpkg baseline in CI.

<p align="center"><a href="https://gizmodata.com"><img src="docs/assets/gizmodata-logo.png" alt="GizmoData" width="56"></a><br>Built by GizmoData™</p>
