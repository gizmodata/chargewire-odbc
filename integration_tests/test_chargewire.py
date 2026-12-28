"""ODBC regressions particular to native Chargewire (run against a real server)."""
import concurrent.futures
import decimal
import os
import time
import threading
import unittest

import pyodbc
import requests

pyodbc.pooling = False
DRIVER = os.environ['HARDCHARGER_DRIVER']
HOST = os.environ.get('HARDCHARGER_HOST', '127.0.0.1')
PORT = os.environ.get('HARDCHARGER_PORT', '31337')
TLS = os.environ.get('HARDCHARGER_USE_ENCRYPTION', 'false')
CA = os.environ.get('HARDCHARGER_TRUSTED_CERTS', '')
BASE = f'Driver={DRIVER};host={HOST};port={PORT};useEncryption={TLS};'
if CA:
    BASE += f'trustedCerts={CA};'
AUTH = 'uid=hardcharger_user;pwd=hardcharger_password;'
HARDCHARGER = os.environ.get('ODBC_EXPECTED_DBMS_NAME', 'Hardcharger') == 'Hardcharger'


def connect(extra='', *, autocommit=True):
    return pyodbc.connect(BASE + AUTH + extra, autocommit=autocommit, timeout=5)


class ChargewireTests(unittest.TestCase):
    def test_branding_and_version(self):
        with connect() as c:
            self.assertEqual(os.environ.get('ODBC_EXPECTED_DRIVER_NAME', 'Chargewire ODBC Driver'), c.getinfo(pyodbc.SQL_DRIVER_NAME))
            self.assertEqual(c.getinfo(pyodbc.SQL_DBMS_NAME), os.environ.get('ODBC_EXPECTED_DBMS_NAME', 'Hardcharger'))
            self.assertEqual(c.getinfo(pyodbc.SQL_DRIVER_VER), os.environ['ODBC_EXPECTED_DRIVER_VERSION'])

    def test_unicode_parameters_and_results(self):
        with connect() as c:
            for value in ['Olá, São Paulo', '東京', '🏎️ Hardcharger 🚀']:
                self.assertEqual(c.execute('SELECT CAST(? AS VARCHAR)', value).fetchval(), value)

    def test_wide_column_metadata_lengths(self):
        label = 'long_column_' * 8 + '東京🚀'
        with connect() as c:
            cur = c.execute('SELECT 42 AS "' + label + '"')
            self.assertEqual(cur.description[0][0], label)
            self.assertEqual(cur.fetchval(), 42)

    def test_untyped_parameters(self):
        with connect() as c:
            for value in ['hello', 42, 2**40, 3.25, b'\x00\xff', b'', True, None]:
                with self.subTest(value=value):
                    self.assertEqual(c.execute('SELECT ?', value).fetchval(), value)
            self.assertEqual(tuple(c.execute('SELECT ?, ?', 'hello', 42).fetchone()), ('hello', 42))
            self.assertEqual(c.execute('SELECT CAST(? AS BLOB)', b'a\x00b').fetchval(), b'a\x00b')

    def test_decimal_binary_null_and_dates(self):
        with connect() as c:
            row = c.execute("SELECT 12345.67::DECIMAL(12,2), from_hex('0001ff'), NULL::VARCHAR, DATE '2026-10-25'").fetchone()
            self.assertEqual(row[0], decimal.Decimal('12345.67'))
            self.assertEqual(bytes(row[1]), b'\x00\x01\xff')
            self.assertIsNone(row[2])
            self.assertEqual(str(row[3]), '2026-10-25')

    def test_bad_credentials_and_bad_catalog_return(self):
        with self.assertRaises(pyodbc.Error):
            pyodbc.connect(BASE + 'uid=hardcharger_user;pwd=wrong;', timeout=3)
        with self.assertRaises(pyodbc.Error):
            connect('defaultCatalog=no_such_catalog;')

    def test_unknown_option_still_connects(self):
        # The driver warns (SQL_SUCCESS_WITH_INFO, 01S00); pyodbc connects as ever.
        with connect('defaultCatalogue=x;') as c:
            self.assertEqual(c.execute('SELECT 42').fetchval(), 42)

    def test_missing_password_is_said_to_be_missing(self):
        with self.assertRaises(pyodbc.Error) as error:
            pyodbc.connect(BASE + 'uid=hardcharger_user;', timeout=5)
        self.assertEqual(error.exception.args[0], '28000')
        self.assertIn('no password was given (set pwd)', str(error.exception))

    def test_encryption_that_does_not_match(self):
        other = BASE.replace(f'useEncryption={TLS}', 'useEncryption=' + ('false' if TLS == 'true' else 'true'))
        with self.assertRaises(pyodbc.Error) as error:
            pyodbc.connect(other + AUTH, timeout=5)
        self.assertEqual(error.exception.args[0], '08S01')
        self.assertIn(f'{"http" if TLS == "true" else "https"}://{HOST}:{PORT}', str(error.exception))
        self.assertIn('set useEncryption=' + TLS, str(error.exception))

    def test_sql_errors_and_recovery(self):
        with connect() as c:
            with self.assertRaises(pyodbc.Error):
                c.execute('SELECT * FROM no_such_table_odbc')
            self.assertEqual(c.execute('SELECT 42').fetchval(), 42)

    def test_prepared_reexecution(self):
        with connect() as c:
            cursor = c.cursor()
            for i in range(10):
                self.assertEqual(cursor.execute('SELECT CAST(? AS BIGINT) + 1', i).fetchval(), i + 1)

    def test_cached_prepared_statement_after_commit(self):
        with connect(autocommit=False) as c:
            cur = c.cursor()
            cur.execute('CREATE TEMP TABLE odbc_prepared_txn (i INTEGER)')
            c.commit()
            sql = 'INSERT INTO odbc_prepared_txn VALUES (?)'
            cur.execute(sql, 1)
            c.commit()
            # The same cursor and SQL object reuse the prepared handle.
            cur.execute(sql, 2)
            c.rollback()
            self.assertEqual(cur.execute('SELECT count(*) FROM odbc_prepared_txn').fetchval(), 1)

    def test_large_stream_and_early_close(self):
        with connect() as c:
            cur = c.execute('SELECT i FROM range(100000) t(i)')
            self.assertEqual(sum(r[0] for r in cur), 4999950000)
            cur.execute('SELECT i FROM range(1000000) t(i)')
            cur.fetchone()
            cur.close()
            self.assertEqual(c.execute('SELECT 7').fetchval(), 7)

    def test_row_count_and_cross_reference(self):
        with connect() as c:
            c.execute('CREATE TEMP TABLE odbc_parent (a INTEGER PRIMARY KEY)')
            c.execute('CREATE TEMP TABLE odbc_child (a INTEGER REFERENCES odbc_parent(a))')
            self.assertEqual(c.execute('INSERT INTO odbc_parent VALUES (1), (2)').rowcount, 2)
            rows = c.cursor().foreignKeys(table='odbc_parent', foreignTable='odbc_child').fetchall()
            self.assertEqual(len(rows), 1)

    def test_nested_schema_metadata(self):
        # Chargewire 2.1 names a nested schema by its path (a part quoted only when it holds a
        # dot or a double quote). The names pass through, and the schema filters of SQLTables,
        # SQLColumns and SQLPrimaryKeys match the dotted spelling.
        with connect() as c:
            c.execute('DROP SCHEMA IF EXISTS odbc_nest CASCADE')
            c.execute('CREATE SCHEMA odbc_nest')
            c.execute('CREATE SCHEMA odbc_nest.inner_s')
            c.execute('CREATE TABLE odbc_nest.inner_s.t (i INTEGER PRIMARY KEY, s VARCHAR)')
            c.execute('CREATE SCHEMA odbc_nest."dot.ted"')
            c.execute('CREATE TABLE odbc_nest."dot.ted".u (j INTEGER)')
            try:
                cur = c.cursor()
                schemas = [r.table_schem for r in cur.tables(catalog='', schema='%', table='', tableType='')]
                for name in ('odbc_nest', 'odbc_nest.inner_s', 'odbc_nest."dot.ted"'):
                    self.assertIn(name, schemas)
                self.assertEqual(sorted((r.table_schem, r.table_name) for r in cur.tables(schema='odbc_nest%')),
                                 [('odbc_nest."dot.ted"', 'u'), ('odbc_nest.inner_s', 't')])
                self.assertEqual([(r.table_schem, r.table_name) for r in cur.tables(schema='odbc_nest.inner_s')],
                                 [('odbc_nest.inner_s', 't')])
                self.assertEqual([(r.table_schem, r.column_name) for r in cur.columns(schema='odbc_nest.inner_s', table='t')],
                                 [('odbc_nest.inner_s', 'i'), ('odbc_nest.inner_s', 's')])
                self.assertEqual([(r.table_schem, r.column_name) for r in cur.columns(schema='odbc_nest."dot.ted"', table='u')],
                                 [('odbc_nest."dot.ted"', 'j')])
                self.assertEqual([r.column_name for r in cur.primaryKeys(schema='odbc_nest.inner_s', table='t')], ['i'])
                # A name read back from SQLTables finds the table again.
                for r in cur.tables(schema='odbc_nest%').fetchall():
                    self.assertTrue(cur.columns(schema=r.table_schem, table=r.table_name).fetchall(), r.table_schem)
            finally:
                c.execute('DROP SCHEMA odbc_nest CASCADE')

    def test_tables_catalog_search_pattern(self):
        # ODBC 3 makes SQLTables' catalog a search pattern. Power Query's Navigator calls
        # SQLTablesW("%", NULL, NULL, "TABLE,VIEW") and showed no tables when "%" went to the
        # server, which matches catalogs exactly (hardcharger-odbc-driver #6).
        with connect() as c:
            for name in ('odbc_pat_lake', 'odbc_pat_lakehouse'):
                c.execute(f"ATTACH IF NOT EXISTS ':memory:' AS {name}")
            try:
                c.execute('CREATE TABLE odbc_pat_lake.main.t1 (i INTEGER)')
                c.execute('CREATE VIEW odbc_pat_lake.main.v1 AS SELECT 1 AS j')
                c.execute('CREATE TABLE odbc_pat_lakehouse.main.t2 (i INTEGER)')
                cur = c.cursor()

                def listed(catalog, table_type=None):
                    return sorted((r.table_cat, r.table_schem, r.table_name, r.table_type)
                                  for r in cur.tables(catalog=catalog, tableType=table_type))

                every = listed(catalog=None, table_type='TABLE,VIEW')
                self.assertIn(('odbc_pat_lake', 'main', 't1', 'TABLE'), every)
                self.assertIn(('odbc_pat_lake', 'main', 'v1', 'VIEW'), every)
                self.assertEqual(listed(catalog='%', table_type='TABLE,VIEW'), every)
                self.assertEqual(listed(catalog='%%', table_type='TABLE,VIEW'), every)
                lake = [('odbc_pat_lake', 'main', 't1', 'TABLE'), ('odbc_pat_lake', 'main', 'v1', 'VIEW')]
                house = [('odbc_pat_lakehouse', 'main', 't2', 'TABLE')]
                self.assertEqual(listed(catalog='odbc_pat_lake%'), lake + house)
                self.assertEqual(listed(catalog='odbc_pat_lake'), lake)  # '_' also matches itself
                self.assertEqual(listed(catalog='odbc\\_pat\\_lake'), lake)  # escaped: the exact name
                self.assertEqual(listed(catalog='odbc_pat_lak_'), lake)
                self.assertEqual(listed(catalog='%house'), house)
                self.assertEqual(listed(catalog='ODBC_PAT_LAKE%'), [])  # case-sensitive
                self.assertEqual(listed(catalog='odbc_pat_nothing%'), [])
            finally:
                for name in ('odbc_pat_lake', 'odbc_pat_lakehouse'):
                    c.execute(f'DETACH DATABASE IF EXISTS {name}')

    # SQLExecDirect without parameters runs the SQL directly (no prepare), so statements the
    # server refuses to prepare run (issue #3). pyodbc calls SQLExecDirectW when no
    # parameters are passed, and SQLPrepare + SQLExecute when some are.
    def setting(self, c, name):
        return c.execute('SELECT value FROM hardcharger_settings() WHERE name = ?', name).fetchval()

    def test_set_hardcharger_setting(self):
        if not HARDCHARGER:
            return  # SET hardcharger.* is Hardcharger's
        with connect() as c:
            c.execute('SET hardcharger.idle_in_transaction_session_timeout = 5')
            self.assertEqual(self.setting(c, 'hardcharger.idle_in_transaction_session_timeout'), '5')
            with connect() as other:  # the setting is the session's own
                self.assertEqual(self.setting(other, 'hardcharger.idle_in_transaction_session_timeout'), '0')
            c.execute('SET hardcharger.query_timeout = 30')
            self.assertEqual(self.setting(c, 'hardcharger.query_timeout'), '30')
            c.execute('SET hardcharger.idle_in_transaction_session_timeout = 0')
            self.assertEqual(self.setting(c, 'hardcharger.idle_in_transaction_session_timeout'), '0')
            c.execute('SET hardcharger.query_timeout = 0')

    def test_set_idle_timeout_ends_idle_transaction(self):
        # The session-loss behaviour on the direct path: a timeout set in SQL on a server
        # started without one ends the idle transaction's session (40000), and the
        # connection stays dead; nothing runs again on a new session.
        if not HARDCHARGER:
            return
        c = connect(autocommit=False)
        c.execute('CREATE OR REPLACE TABLE odbc_direct_idle (i INTEGER)')
        c.commit()
        c.execute('SET hardcharger.idle_in_transaction_session_timeout = 1')
        c.execute('INSERT INTO odbc_direct_idle VALUES (1)')
        time.sleep(8)  # the server ends the session within 5 s after the 1 s timeout
        with self.assertRaises(pyodbc.Error) as error:
            c.execute('INSERT INTO odbc_direct_idle VALUES (2)')
        state, message = error.exception.args[0], error.exception.args[1]
        self.assertEqual(state, '40000', message)
        self.assertIn('idle_in_transaction', message)
        with self.assertRaises(pyodbc.Error):
            c.execute('INSERT INTO odbc_direct_idle VALUES (3)')
        c.rollback()
        c.close()
        with connect() as check:
            self.assertEqual(check.execute('SELECT count(*) FROM odbc_direct_idle').fetchval(), 0)
            check.execute('DROP TABLE odbc_direct_idle')

    def test_kill_session(self):
        if not HARDCHARGER:
            return  # KILL SESSION is Hardcharger's
        victim = connect()
        session = victim.execute('SELECT CAST(HARDCHARGER_CURRENT_SESSION() AS VARCHAR)').fetchval()
        with connect() as killer:
            killer.execute(f"KILL SESSION '{session}'")
            # The killing connection carries on.
            self.assertEqual(killer.execute('SELECT 21').fetchval(), 21)
        with self.assertRaises(pyodbc.Error) as error:
            victim.execute('SELECT 1')
        self.assertEqual(error.exception.args[0], '08S01', error.exception.args[1])
        self.assertIn('reason killed', error.exception.args[1])
        # Dead for good: the driver doesn't open a new session behind the application's back.
        with self.assertRaises(pyodbc.Error) as again:
            victim.execute('SELECT 2')
        self.assertEqual(again.exception.args[0], '08S01', again.exception.args[1])
        victim.close()

    def test_direct_statement_results(self):
        with connect() as c:
            cur = c.cursor()
            cur.execute('SELECT 1 AS a, 2 AS b')
            self.assertEqual([d[0] for d in cur.description], ['a', 'b'])
            self.assertEqual(tuple(cur.fetchone()), (1, 2))
            self.assertFalse(cur.nextset())
            # A statement without rows on the same cursor has no result columns.
            cur.execute('CREATE OR REPLACE TEMP TABLE odbc_direct (i INTEGER, s VARCHAR)')
            self.assertIsNone(cur.description)
            self.assertEqual(cur.execute("INSERT INTO odbc_direct VALUES (1, 'a'), (2, 'b'), (3, NULL)").rowcount, 3)
            self.assertIsNone(cur.description)
            self.assertFalse(cur.nextset())
            self.assertEqual(cur.execute('UPDATE odbc_direct SET s = NULL WHERE i < 3').rowcount, 2)
            self.assertEqual(cur.execute('SELECT count(*) FROM odbc_direct WHERE s IS NULL').fetchval(), 3)
            # Server SQLSTATEs pass through, and the cursor recovers.
            with self.assertRaises(pyodbc.Error) as error:
                cur.execute('SELEC 1')
            self.assertEqual(error.exception.args[0], '42601', error.exception.args[1])
            self.assertEqual(cur.execute('SELECT 22').fetchval(), 22)

    def test_access_token_aliases(self):
        scheme = 'https' if TLS == 'true' else 'http'
        response = requests.post(f'{scheme}://{HOST}:{PORT}/chargewire/v1/auth/token',
                                 json={'grant_type': 'password', 'username': 'hardcharger_user', 'password': 'hardcharger_password'},
                                 verify=CA or True, timeout=5)
        response.raise_for_status()
        token = response.json()['access_token']
        with pyodbc.connect(BASE + f'authType=access_token;token={token};', autocommit=True) as c:
            self.assertEqual(c.execute('SELECT 11').fetchval(), 11)
        with pyodbc.connect(BASE + f'authType=token;token={token};', autocommit=True) as c:
            self.assertEqual(c.execute('SELECT 12').fetchval(), 12)

    def test_cancel_running_query(self):
        with connect() as c:
            cur = c.cursor()
            executing = threading.Event()
            def run():
                try:
                    cur.execute('SELECT sum(a.i*b.i) FROM range(10000000) a(i), range(10000000) b(i)')
                    executing.set()
                    cur.fetchone()
                except pyodbc.Error as error:
                    self.assertIn(error.args[0], {'HY008', '57014', 'HY010'})
                    return True
                return False
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                future = pool.submit(run)
                # Prefer cancellation during SQLFetch, after Execute returned its
                # schema. If the server is still in Execute, cancel that instead.
                executing.wait(timeout=5)
                time.sleep(.05)
                cur.cancel()
                self.assertTrue(future.result(timeout=10))
            self.assertEqual(c.execute('SELECT 13').fetchval(), 13)

    def test_query_timeout(self):
        with connect() as c:
            c.timeout = 1
            with self.assertRaises(pyodbc.Error) as error:
                c.execute('SELECT sum(a.i*b.i) FROM range(10000000) a(i), range(10000000) b(i)').fetchone()
            self.assertIn(error.exception.args[0], {'HYT00', '57014'})
            self.assertEqual(c.execute('SELECT 14').fetchval(), 14)

    def test_query_tag(self):
        with connect('queryTag={{"app":"odbc-regression"}}};') as c:
            self.assertEqual(c.execute('SELECT 55').fetchval(), 55)
        with self.assertRaises(pyodbc.Error):
            connect('queryTag=invalid-json;')

    def test_native_uri(self):
        for scheme in ('chargewire', 'https' if TLS == 'true' else 'http'):
            uri = f'{scheme}://{HOST}:{PORT}' + ('?tls=false' if scheme == 'chargewire' and TLS != 'true' else '')
            options = f'Driver={DRIVER};uri={uri};' + AUTH
            if CA:
                options += f'trustedCerts={CA};'
            with pyodbc.connect(options, autocommit=True, timeout=5) as c:
                self.assertEqual(c.execute('SELECT CAST(? AS VARCHAR)', 'uri').fetchval(), 'uri')

    def test_dsn_with_native_uri(self):
        with pyodbc.connect('DSN=' + os.environ['HARDCHARGER_TEST_DSN'], autocommit=True, timeout=5) as c:
            self.assertEqual(c.execute('SELECT CAST(? AS VARCHAR)', 'dsn-uri').fetchval(), 'dsn-uri')

    def test_invalid_uri_does_not_expose_credentials(self):
        with self.assertRaises(pyodbc.Error) as error:
            pyodbc.connect(f'Driver={DRIVER};uri=chargewire://user:uri-secret@localhost;', timeout=3)
        self.assertNotIn('uri-secret', str(error.exception))

    def test_client_certificate_sign_in(self):
        if TLS != 'true':
            return
        extra = ('authType=client_certificate;clientCertificate=' + os.environ['HARDCHARGER_CLIENT_CERT'] +
                 ';clientKey=' + os.environ['HARDCHARGER_CLIENT_KEY'] + ';')
        with pyodbc.connect(BASE + extra, autocommit=True, timeout=5) as c:
            self.assertEqual(c.execute('SELECT 56').fetchval(), 56)

    def test_tls_certificate_rejection(self):
        if TLS != 'true':
            return
        with self.assertRaises(pyodbc.Error):
            pyodbc.connect(f'Driver={DRIVER};host={HOST};port={PORT};useEncryption=true;' + AUTH, timeout=3)


if __name__ == '__main__':
    unittest.main(verbosity=2)
