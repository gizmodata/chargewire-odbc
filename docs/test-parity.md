# Regression coverage

Baseline: GizmoSQL ODBC 1.1.3, commit `99d236a`, with 174 GoogleTest cases.
The generic Chargewire binary has 292 cases: the original assertions, equivalent native
TCP/TLS option tests, connection-option/string, URI and DSN-editor regressions, parameter-array
regressions (column-wise/row-wise addresses, bind offsets, refusals, conversions), session-loss
error mapping, the pre-rename protocol fallback, and five ResumeTimeout cases against a stub
server that answers `server_resuming` (retries then success, the deadline's `HYT01`, `0` for one
attempt, invalid values, a sign-in held 25 s under a 5 s login timeout), and 35 cases of
connections that fail (nothing listening, unknown host, a server that never answers over HTTP and
TLS, encryption that does not match either way, another web server, untrusted/expired/not yet
valid/wrong-name certificates, an intermediate CA alone, client certificates required or refused,
unusable certificate files, a missing password, a first connection that is dropped), of credentials and
keys given in the wrong place, which no message repeats, of options and URI
parameters that are not known, and of what the login timeout must not cut short.
Product wrappers compile these same sources and can add profile tests.

Read-only coverage includes creation and lazy confirmation, one-way access-mode changes,
server-imposed restrictions, refusal by older servers, and closing an unconfirmed connection.
Three live cases verify the property, the standard access-mode attribute, and that an ordinary
writer can still update data visible to a read-only connection. CI requires these cases;
absence of server support is a failure, not a skip.

Inherited live coverage: 15 C metadata/parameter/key cases, 9 C transaction cases and
6 pyodbc cases. C fixtures fail if any case is skipped. Additional native Chargewire coverage
has 29 cases: branding/version, Unicode values and metadata, untyped/binary/NULL parameters,
errors/recovery, prepared reuse across commit/rollback, large streams/early close, update
counts and key metadata, access tokens, cancellation, timeouts, JSON query tags, URI
connections, DSN lookup and credential redaction, certificate sign-in and certificate rejection,
and statements run directly by `SQLExecDirect` (`SET hardcharger.*` read back from
`hardcharger_settings()`, a timeout set in SQL ending an idle transaction, `KILL SESSION` of a
second connection, result columns/row counts/`SQLMoreResults`/SQLSTATEs on the direct path).
Arrays of parameters have 5 C cases (5000 column-wise sets, row-wise sets at bind-offset-relative
addresses as pyodbc binds them, SQL_PARAM_IGNORE, refusals that must return a specific SQLSTATE, and `SQLExecDirect` with and
without bound parameters, single and arrays)
and 6 pyodbc `fast_executemany` cases that read every row back and compare it with what was sent.
Session loss has 3 C cases (a transaction begun in SQL and one with autocommit off, each left
idle past the server's 1 s idle-in-transaction timeout: SQLSTATE 40000 naming the reason,
`SQL_ATTR_CONNECTION_DEAD`, rollback and disconnect succeed, nothing committed; and `KILL SESSION`
run through the driver ending a second connection's session: 08S01, reason killed, dead) and 5 pyodbc
cases (the same two, a control transaction kept alive, a closed session and a killed one, 08S01).
A C suite loads the driver library without a driver manager and checks its own answers for a
statement with no result set (24000, never the previous result or a crash).
Certificate cases apply to TLS. Hardcharger-specific session/instrumentation behavior
is tested in the product wrapper.

Every platform runs the same core suites against Hardcharger 2.13.0. Before publication,
the test-server downloader accepts only a successful server workflow on the current main
commit, checks version/commit provenance and archive checksums, and labels the server as an
unpublished candidate. After publication it uses the release with checksum/version checks. Python
coverage runs over HTTP and verified TLS. Windows publication additionally installs
the signed MSI and repeats the Python suites through its installed signed DLL.
Missing binaries, failures, unsigned files or installer failures block publication.
