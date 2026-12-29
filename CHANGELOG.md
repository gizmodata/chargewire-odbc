# Changelog

## [Unreleased]

Needs the Chargewire C++ SDK release with `ConnectOptions::login_timeout` and `Error::failure()`.

### Added

- `LoginTimeout` (seconds, default 30, `0` for no limit): how long connecting waits for a server
  that can't be reached or never answers. It wins over `SQL_ATTR_LOGIN_TIMEOUT`. Each try of a sign-in or
  of opening the session has at least 120 s.
- A connection option the driver doesn't know is reported: the connection succeeds with
  `SQL_SUCCESS_WITH_INFO` and SQLSTATE `01S00`. An option close to a known one is named with that one;
  any other is not, since it may be the rest of a password with a `;` in it. Keywords that driver managers, Excel and OLE DB add for themselves are not reported.

### Changed

- The login timeout covers a server that takes the connection and never answers, which was waited
  for without end, and is no longer doubled (a 3 s login timeout took 6 s). Unset, it is 30 s
  (it was 10 s, taken twice), and `SQLGetConnectAttr(SQL_ATTR_LOGIN_TIMEOUT)` reports 30. An
  application that sets it to `0` waits without a limit, as ODBC says; it got the default before.
- An unknown option with a space in its name warns with SQLSTATE `01S00` instead of `01000`, and the
  ones OLE DB adds (`Persist Security Info` and others) no longer warn.

### Fixed

- Errors while connecting say what is wrong, with which server (`https://host:port`), and which
  option to change: a server without TLS or one that needs it, an untrusted, expired, not yet
  valid or wrong-name certificate, an intermediate CA trusted without the one above it, a client
  certificate that the server requires or refused, a certificate file that is missing or not PEM, a
  password that was not given, a host that is not found, and another web server on the port (which was "the sign-in
  answer has no access_token", or its HTML page). SQLSTATEs are as before.
- No message repeats what may be a credential: a user name and password in `host` or in a URI, the text of
  a key given where its file's path belongs, or the bad value of `port`, `authType` or a number of seconds.
  When a `uri` has an `@` in it, no message shows its host, port or path either.
- A `token` with a line break or another control character within it is refused before anything is sent; it
  broke the request's header. White space after a token (one read from a file) is dropped.
- A host name with a dead first address connects to the next one instead of using up the login timeout.
- An unknown parameter in a connection URI is answered with what to write instead: a connection option goes
  after the URI, and `tls` is the only parameter.
- An answer with no body that closes the connection no longer crashes the driver.
- On Windows, a certificate or key file with a non-ASCII letter in its path (`C:\Users\Zoë\ca.pem`) can be
  read.
- macOS builds compile against the headers of the OpenSSL they link (openssl@3), not those of
  Homebrew's default OpenSSL 4 next to unixODBC's.

## [2.5.1] - 2026-11-19

Built on Chargewire C++ SDK 2.5.0.

### Fixed

- `SQLTables` treats its catalog argument as a search pattern under ODBC 3, as the ODBC
  specification requires. `SQLTables("%", NULL, NULL, "TABLE,VIEW")`, Power Query's
  Navigator call in Power BI and Excel, returned no rows because the server matches
  catalog names exactly; it now lists every catalog's tables
  ([hardcharger-odbc-driver#6](https://github.com/gizmodata/hardcharger-odbc-driver/issues/6)).
  A catalog of only `%` lists every catalog. A pattern without wildcards is unescaped
  (`my\_lake` finds `my_lake`). Any other pattern (`la%`, `my_lake`) lists all catalogs
  and keeps the matching rows. `_` matches one character, and matching is case-sensitive.
  Under ODBC 2 the catalog remains a plain name.

## [2.5.0] - 2026-11-14

### Added

- `ReadOnly=true` requests an enforced read-only session at creation, including lazy
  connections. The driver requires server confirmation; unsupported or ignored requests fail.

### Changed

- Built on published Chargewire C++ SDK 2.5.0. CI requires read-only live coverage on every
  platform and the installed signed Windows driver, using a verified Hardcharger 2.13.0
  release or successful main candidate before that server release is published.
- Manual full-platform validation on an immutable `vX.Y.Z-validation.N` tag can sign and
  test the installed Windows driver without publishing. Validation tags do not trigger
  push builds or release publication, and the signing environment keeps its existing
  `v*` tag restriction.
- `SQL_ATTR_ACCESS_MODE=SQL_MODE_READ_ONLY` now requires enforcement instead of returning
  a read-write substitution warning. The restriction is one-way, including before connection.
  An ignored transition closes the connection. Ordinary connections remain compatible with
  servers without read-only sessions; lost sessions still require an explicit reconnect.

## [2.4.0] - 2026-11-07

Built on Chargewire C++ 2.4.1.

### Added

- **Connecting to a stopped server starts nothing** (Chargewire spec §11.2, lazy connect). When
  the server's discovery document says `"state": "stopped"` (GizmoData Cloud's stand-in for a
  stopped auto-resume server), `SQLDriverConnect` returns a connection without signing in or
  opening a session. `SQL_ATTR_CONNECTION_DEAD` reports it alive, `SQLGetInfo` answers from
  the driver's own values, and `SQLDisconnect` closes it, all without sending anything. The
  first statement or catalog function signs in (starting the server, and
  waiting for it as `ResumeTimeout` allows) and opens the session; a wrong password is
  reported there, with `28000`. A pool that opens and checks connections on a timer no longer
  starts a stopped server. A server that serves is signed in to at connect, as before.
  A product's session settings (the Hardcharger driver's `queryTag` and `sessionTag`, set with
  `SET SESSION` as the session opens) wait too: they go on the session just before that first
  request, and a refused one fails that request with the SQLSTATE a connect would have failed
  with (and every request after it until they are set).

### Changed

- On the Chargewire C++ client whose lazy connect keeps session options (spec §11.2, as
  clarified for 2.4.1). On a connection to a stopped server, autocommit turned off before the
  first statement now goes with the session's creation instead of a separate request right after
  it. `SQLSetConnectAttr(SQL_ATTR_AUTOCOMMIT)` and `SQLEndTran` before the first statement keep
  sending nothing and don't run a product's session settings: the driver begins a transaction
  only as a statement runs. Tests now pin both.
- Built on the Chargewire C++ client whose closes and cancels never sign in and give up within
  seconds on a server that is resuming. `SQLCancel` while a statement runs, and `SQLCloseCursor`
  on a split result not read to its end, now never sign in either (2.3.3 covered disconnects and
  freed statements). The driver no longer keeps its own copy of the token: a disconnect reads
  the client's current token without renewing it.

### Fixed

- **A connection whose token the server refused for good reports itself dead.** After
  `invalid_token` with reason `token_revoked`, `credentials_changed` or `principal_dropped`, or
  `token_expired` for a token the driver doesn't renew (an access token from the connection
  string, a token exchange, a browser sign-in), `SQL_ATTR_CONNECTION_DEAD` stayed false, so a
  pool kept handing out a connection whose every request failed with `28000`. Such a connection
  is now dead, as one whose session was lost is, and the error says to reconnect. A refusal
  without a reason, or an expired password or certificate sign-in (renewed on the next
  request), leaves the connection as it was. Asking for `SQL_ATTR_CONNECTION_DEAD` sends
  nothing to the server.

## [2.3.3] - 2026-11-06

### Fixed

- **Disconnecting and freeing statements never sign in.** The Chargewire client renews a
  password or client-certificate sign-in shortly before its token expires, on whatever request
  comes next, so an `SQLDisconnect` or `SQLFreeHandle(SQL_HANDLE_STMT)` late in a token's life
  signed in again just to close. On a server that was stopped and wakes on a sign-in (a
  hosting service's auto-resume), that started it again for nobody, or undid a person's Stop,
  and the disconnect then waited for it to resume (up to `ResumeTimeout`) for each prepared
  statement. Now:
  - freeing a prepared statement sends nothing; its close goes ahead of the connection's next
    request that does work (which renews the token as before), or the session's end frees it;
  - `SQLDisconnect` sends every request with the token the connection already has, never
    renewed: a refused or expired token means the session is gone anyway, so the disconnect
    succeeds. It sends the session's close, which also frees the session's prepared
    statements (so they send nothing), and waits at most 3 s on a server that is resuming
    (a split result left open sends its cancel first, at most 5 s).
  - Requests that do work renew the token as before.

  Still renewed by the Chargewire C++ client, to be fixed there: `SQLCancel` while a statement
  runs, and `SQLCloseCursor` on a split result not read to its end, on a live connection.

## [2.3.2] - 2026-11-06

### Changed

- Build on Chargewire C++ 2.3.0 for reusable HTTP connections and efficient Arrow stream reads. The ODBC API and connection defaults are unchanged; the live suites continue to verify compatibility with released Hardcharger 2.7.0 over HTTP and verified TLS.

## [2.3.1] - 2026-11-05

For Chargewire 2.2.0 and Hardcharger 2.7.0. Built on the Chargewire C++ client of release 2.2.2.

### Fixed

- **A fully qualified host name connects over TLS.** A host written with a final dot
  (`db.example.com.`, in a URI or the `host` property) failed every connection with "the TLS
  handshake ... failed: certificate verify failed": the client sent the name with the dot as
  the TLS server name and checked the certificate against it. Chargewire C++ client 2.2.2 uses
  the name without the final dot for both, as certificates and SNI carry it (RFC 6066 §3).

## [2.3.0] - 2026-11-05

For Chargewire 2.2.0 and Hardcharger 2.7.0. Built on the Chargewire C++ client of release 2.2.0.

### Added

- **A product wrapper can choose the default port per host.** `DriverProfile` has a new
  optional `default_port_for_host` hook: when a DSN or connection string gives a `host` but no
  `port`, the driver uses `default_port_for_host(host)`, and without the hook the profile's
  `default_port` for every host, as before. An explicit `port` (or a URI's port) always wins.
  `DefaultPortForHost(profile, host)` applies the rule, and `BuildConnectOptions` takes an
  optional profile so wrappers can test it. The generic driver sets no hook, so its default
  stays 443 for every host. Existing wrappers compile unchanged.

## [2.2.0] - 2026-11-05

For Chargewire 2.2.0 and Hardcharger 2.7.0. Built on the Chargewire C++ client of release 2.2.0.

### Added

- **Connecting to a server that is resuming.** A server that was stopped and is starting
  again (for example one a hosting service stopped while idle and wakes on the first sign-in)
  answers `server_resuming` (Chargewire spec §11.2) until it serves. The driver now waits the
  time the server asks for and sends the same request again, the sign-in included, so
  connecting just takes longer while the server starts. The new `ResumeTimeout` property
  (DSN or connection string, seconds, default `600`, `0` turns the retry off) bounds the
  wait; after it the call fails with SQLSTATE `HYT01` and the server's message. A value that
  is not a whole number of seconds from 0 to 86400 is refused with `HY024`.

### Fixed

- `SQLExecDirect` without bound parameters runs the statement directly on Chargewire's
  statements endpoint instead of preparing it first, so statements a server refuses to prepare
  run through the driver: Hardcharger's `SET hardcharger.*` (for example
  `SET hardcharger.idle_in_transaction_session_timeout = 60` or `SET hardcharger.query_timeout = 30`)
  and `KILL SESSION '<id>'` failed with "can't be prepared; run them directly" (issue #3). It also
  saves a round trip per statement. Result columns, `SQLRowCount`, `SQLMoreResults`, server
  SQLSTATEs, cancellation, query timeouts and the session-loss handling of 2.1.0 (`40000` for
  `idle_in_transaction`, `SQL_ATTR_CONNECTION_DEAD`, nothing ever run again) work as before.
  `SQLPrepare` + `SQLExecute` still prepare.
- `SQLExecDirect` with bound parameters sends them. Before, it ignored them, so
  `SQLBindParameter` + `SQLExecDirect("... ?")` failed with "Values were not provided"; single
  parameters and parameter arrays (`SQL_ATTR_PARAMSET_SIZE`, status array, rows processed) now
  work as with `SQLPrepare` + `SQLExecute`.
- A statement without rows (DML, DDL, `SET`) run on a handle whose previous statement returned
  rows reported that statement's result columns (`SQLNumResultCols`, pyodbc's
  `cursor.description`), and `SQLFetch` read the previous result. It now has no result columns
  and no cursor.
- `SQLFetch` and `SQLGetData` on a statement with no result set (after a statement without rows,
  or after `SQLFreeStmt(SQL_CLOSE)`) crashed the application when it called the driver without
  a driver manager; they now fail with `24000` (invalid cursor state). `SQLCloseCursor` without
  an open cursor reported `28000` (invalid authorization) and now reports `24000`.

### Changed

- Built on the Chargewire C++ client of release 2.2.0 (`third_party/chargewire`), which retries
  `server_resuming`, waiting at least 1 s between attempts. The client identifies itself as
  `chargewire-client-cpp/2.2.0`. `SQL_ATTR_LOGIN_TIMEOUT` bounds the TCP connection and TLS
  handshake only, as before, now documented: a sign-in a resuming server holds (up to 25 s)
  is still answered.
- New live tests: `SET hardcharger.*` read back from `hardcharger_settings()`, a timeout set in
  SQL ending an idle transaction (`40000`), `KILL SESSION` of a second connection (`08S01`,
  reason `killed`, connection dead), bound-parameter `SQLExecDirect`, and a C suite
  (`test_no_manager`) that loads the driver library and calls it without a driver manager.

## [2.1.0] - 2026-11-04

For Chargewire 2.1.0 and Hardcharger 2.7.0. Built on the Chargewire C++ client of release 2.1.0.

### Fixed

- A session the server ended because its transaction sat idle (Chargewire 2.1 `session_ended`,
  reason `idle_in_transaction`, Hardcharger's `idle_in_transaction_session_timeout`) now fails
  the statement with SQLSTATE `40000` (transaction rollback) and a message that names the reason
  and says the transaction was rolled back. Before, it reported `28000` (invalid authorization)
  with only the server's text. The driver never replaces a lost session and never runs a
  statement again, so a statement can't commit on its own after its transaction was rolled back.
- A connection whose session the server no longer has (`session_not_found`: closed, evicted
  after idling, or the server restarted) or ended for any reason now reports
  `SQL_ATTR_CONNECTION_DEAD` true, so connection pools discard it instead of handing it out
  again; before, it stayed "alive" and every statement on it failed. `session_not_found` and a
  `killed` session report `08S01` (they reported `HY000` and `28000`), and the message says what
  happened and that the application must reconnect. A rollback of the transaction the server
  already rolled back succeeds, and disconnecting makes no request.

### Changed

- The C and Python live suites run against Hardcharger 2.7.0, and again on a server restarted
  with a 1 s idle-in-transaction timeout for the new session-loss suites. A regression checks
  that nested schemas (`CREATE SCHEMA a.b`) come back from `SQLTables`, `SQLColumns` and
  `SQLPrimaryKeys` by their path (`a.b`, `a."dot.ted"`) and that the schema filters match that
  spelling; this needed no driver change.
- The client identifies itself as `chargewire-client-cpp/2.1.0` (it said 1.0.1).
## [2.0.0] - 2026-10-29

The driver for the protocol under its new name, Chargewire (Chargewire ODBC Driver, `chargewire-odbc`).
It works with servers on either side of the rename, and pyodbc `fast_executemany` works.

- Initialize wrapper submodules before Windows signing and print failed negative-control diagnostics.
- Add the Homebrew unixODBC runtime path to Linux formula installations.

### Changed

- The driver speaks Chargewire, the protocol's new name. It registers as Chargewire ODBC
  Driver, ships as `chargewire-odbc`, and takes `chargewire://` URIs with the default mount
  path `/chargewire`. Connection strings and DSN settings written before the rename keep
  working unchanged: their URI scheme and default mount path are read as the new ones.
  A DSN or connection string that names the driver by its earlier registered name must
  name Chargewire ODBC Driver instead.
- The driver also works with servers from before the rename: on its first request it
  finds out which spelling of the protocol a server speaks and uses that one.

### Fixed

- pyodbc `fast_executemany` crashed the process (segfault) on every batch, even 5 rows. Arrays of
  parameters now work: the driver honors `SQL_ATTR_PARAMSET_SIZE`, column-wise and row-wise
  `SQL_ATTR_PARAM_BIND_TYPE`, `SQL_ATTR_PARAM_BIND_OFFSET_PTR`, `SQL_ATTR_PARAM_OPERATION_PTR`,
  `SQL_ATTR_PARAMS_PROCESSED_PTR` and the parameter status array, and sends all parameter sets
  in one request (one execution per set). Before, it read pyodbc's offset-relative buffer
  addresses as real pointers, and an ordinary column-wise array inserted only its first row
  while reporting success.
- Parameter values the driver cannot send (data-at-execution, invalid lengths or indicators, a
  null data pointer for a non-NULL value, an unsupported C type, a value out of the column's
  range) now fail with `SQL_ERROR`, a diagnostic naming the parameter set and parameter, and
  `SQL_PARAM_ERROR` in the status array, instead of reading invalid memory or being truncated.
- `SQLDescribeParam` reports DECIMAL precision and scale, and the fractional-second digits of
  TIMESTAMP and TIME parameters (6 for microseconds). pyodbc sizes its fast-path buffers from
  these values: before, it refused decimals with a fraction and cut timestamps to milliseconds.
- `SQL_C_NUMERIC`, `SQL_C_GUID` and `SQL_C_TYPE_TIME` parameters, integer and float conversions
  between C and column types, and `SQL_C_CHAR`/`SQL_C_WCHAR` values without a terminator are
  now converted exactly.
- `SQLFreeStmt(SQL_RESET_PARAMS)` releases parameter bindings instead of doing nothing, and a
  prepared statement no longer re-sends the previous execution's parameters when none are bound.

## [1.0.0] - 2026-10-25

- Generic native Chargewire ODBC driver over HTTP/HTTPS and Arrow IPC.
- Shared ODBC implementation and profile hooks for thin product wrappers.
- chargewire://, https:// and http:// URIs with verified TLS by default.
- Retain GizmoSQL compatibility tests; add URI, Unicode, binary/NULL parameter,
  cancellation, timeout and transaction regressions.
- URI-aware Windows DSN editor, preserved advanced options and certificate sign-in.
- Signed Windows DLL/MSI; Linux x64/ARM64 and macOS ARM64 libraries.
