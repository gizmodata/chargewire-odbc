/*
 * Copyright (C) 2020-2022 Dremio Corporation
 * Copyright (C) 2026 GizmoData LLC
 *
 * See "LICENSE" for license information.
 */

#include "chargewire_connection.h"

#include <odbcabstraction/platform.h>
#include <odbcabstraction/utils.h>

#include "chargewire_client.h"
#include "connection_failures.h"
#include "driver_profile.h"


#include "chargewire_statement.h"

#include "utils.h"

#include <boost/algorithm/string/join.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/optional.hpp>
#include <odbcabstraction/exceptions.h>

#include <fstream>
#include "browser.h"
#include <sql.h>
#include <sqlext.h>



#ifndef NI_MAXHOST
#define NI_MAXHOST 1025
#endif

namespace driver {
namespace chargewire_odbc {

using arrow::Result;
using arrow::Status;
using driver::odbcabstraction::AsBool;
using driver::odbcabstraction::Connection;
using driver::odbcabstraction::DriverException;
using driver::odbcabstraction::CommunicationException;
using driver::odbcabstraction::OdbcVersion;
using driver::odbcabstraction::Statement;

const std::string ChargewireConnection::DSN = "dsn";
const std::string ChargewireConnection::DRIVER = "driver";
const std::string ChargewireConnection::HOST = "host";
const std::string ChargewireConnection::PORT = "port";
const std::string ChargewireConnection::USER = "user";
const std::string ChargewireConnection::USER_ID = "user id";
const std::string ChargewireConnection::UID = "uid";
const std::string ChargewireConnection::PASSWORD = "password";
const std::string ChargewireConnection::PWD = "pwd";
const std::string ChargewireConnection::TOKEN = "token";
const std::string ChargewireConnection::USE_ENCRYPTION = "useEncryption";
const std::string ChargewireConnection::DISABLE_CERTIFICATE_VERIFICATION = "disableCertificateVerification";
const std::string ChargewireConnection::TRUSTED_CERTS = "trustedCerts";
const std::string ChargewireConnection::USE_SYSTEM_TRUST_STORE = "useSystemTrustStore";
const std::string ChargewireConnection::STRING_COLUMN_LENGTH = "StringColumnLength";
const std::string ChargewireConnection::USE_EXTENDED_FLIGHTSQL_BUFFER = "UseExtendedFlightSQLBuffer";
const std::string ChargewireConnection::USE_WIDE_CHAR = "UseWideChar";
const std::string ChargewireConnection::CHUNK_BUFFER_CAPACITY = "ChunkBufferCapacity";
const std::string ChargewireConnection::HIDE_SQL_TABLES_LISTING = "HideSQLTablesListing";
const std::string ChargewireConnection::AUTH_TYPE = "authType";
const std::string ChargewireConnection::OAUTH_SERVER_PORT = "oauthServerPort";
const std::string ChargewireConnection::SEND_PING_FRAME = "SendPingFrame";
const std::string ChargewireConnection::PING_FRAME_INTERVAL_MS = "PingFrameIntervalMilliseconds";
const std::string ChargewireConnection::PING_FRAME_TIMEOUT_MS = "PingFrameTimeoutMilliseconds";
const std::string ChargewireConnection::MAX_PINGS_WITHOUT_DATA = "MaxPingsWithoutData";
const std::string ChargewireConnection::DEFAULT_CATALOG = "defaultCatalog";
const std::string ChargewireConnection::RESUME_TIMEOUT = "ResumeTimeout";
const std::string ChargewireConnection::LOGIN_TIMEOUT_SECONDS = "LoginTimeout";
const std::string ChargewireConnection::READ_ONLY = "ReadOnly";

const std::vector<std::string> ChargewireConnection::ALL_KEYS = {
    ChargewireConnection::DSN, ChargewireConnection::DRIVER, ChargewireConnection::HOST, ChargewireConnection::PORT,
    ChargewireConnection::TOKEN, ChargewireConnection::UID, ChargewireConnection::PWD,
    ChargewireConnection::USE_ENCRYPTION, ChargewireConnection::TRUSTED_CERTS, ChargewireConnection::USE_SYSTEM_TRUST_STORE,
    ChargewireConnection::DISABLE_CERTIFICATE_VERIFICATION, ChargewireConnection::AUTH_TYPE,
    ChargewireConnection::DEFAULT_CATALOG, ChargewireConnection::READ_ONLY, "uri"};

namespace {

const std::set<std::string, odbcabstraction::CaseInsensitiveComparator> BUILT_IN_PROPERTIES = {
    ChargewireConnection::HOST,
    ChargewireConnection::PORT,
    ChargewireConnection::USER,
    ChargewireConnection::USER_ID,
    ChargewireConnection::UID,
    ChargewireConnection::PASSWORD,
    ChargewireConnection::PWD,
    ChargewireConnection::TOKEN,
    ChargewireConnection::USE_ENCRYPTION,
    ChargewireConnection::DISABLE_CERTIFICATE_VERIFICATION,
    ChargewireConnection::TRUSTED_CERTS,
    ChargewireConnection::USE_SYSTEM_TRUST_STORE,
    ChargewireConnection::STRING_COLUMN_LENGTH,
    ChargewireConnection::USE_WIDE_CHAR,
    ChargewireConnection::USE_EXTENDED_FLIGHTSQL_BUFFER,
    ChargewireConnection::AUTH_TYPE,
    ChargewireConnection::OAUTH_SERVER_PORT,
    ChargewireConnection::SEND_PING_FRAME,
    ChargewireConnection::PING_FRAME_INTERVAL_MS,
    ChargewireConnection::PING_FRAME_TIMEOUT_MS,
    ChargewireConnection::MAX_PINGS_WITHOUT_DATA,
    ChargewireConnection::DEFAULT_CATALOG,
    ChargewireConnection::RESUME_TIMEOUT,
    ChargewireConnection::LOGIN_TIMEOUT_SECONDS,
    ChargewireConnection::READ_ONLY
};

Connection::ConnPropertyMap::const_iterator
TrackMissingRequiredProperty(const std::string &property,
                             const Connection::ConnPropertyMap &properties,
                             std::vector<std::string> &missing_attr) {
  auto prop_iter =
      properties.find(property);
  if (properties.end() == prop_iter) {
    missing_attr.push_back(property);
  }
  return prop_iter;
}
} // namespace

namespace {
std::string Property(const Connection::ConnPropertyMap& p, const std::string& k, const std::string& fallback = "") {
  auto it = p.find(k); return it == p.end() ? fallback : it->second;
}
std::string QuoteIdentifier(const std::string& s) {
  std::string result = "\"";
  for (char c : s) { result += c; if (c == '\"') result += c; }
  return result + "\"";
}
}
namespace {
// A token that goes in a request header. White space after it (a token read from a file) is not part
// of it; a line break or another control character within it would end the header early.
std::string HeaderToken(const Connection::ConnPropertyMap& p) {
  std::string token = Property(p, ChargewireConnection::TOKEN);
  token.erase(token.find_last_not_of(" \t\r\n\v\f") + 1);
  if (std::any_of(token.begin(), token.end(), [](unsigned char c) { return c < 0x20 || c == 0x7F; })) {
    throw DriverException("token has a line break or another control character in it, so it was not sent. Check that the token was "
                          "copied whole and alone.", "28000");
  }
  return token;
}
// A property that is a whole number of seconds up to a day; `zero` says what 0 means.
unsigned long Seconds(const Connection::ConnPropertyMap& p, const std::string& name, const std::string& fallback, const char* zero) {
  const auto value = Property(p, name, fallback);
  constexpr unsigned long kMost = 86400;
  unsigned long seconds = 0;
  bool valid = !value.empty() && value.find_first_not_of("0123456789") == std::string::npos;
  if (valid) {
    try { seconds = std::stoul(value); } catch (...) { valid = false; }
  }
  if (!valid || seconds > kMost)
    throw DriverException(name + " must be a whole number of seconds from 0 (" + zero + ") to 86400", "HY024");
  return seconds;
}
}
std::chrono::milliseconds ChargewireConnection::min_sign_in_wait = std::chrono::minutes(2);
int DefaultPortForHost(const DriverProfile& profile, const std::string& host) {
  return profile.default_port_for_host ? profile.default_port_for_host(host) : profile.default_port;
}
chargewire::client::ConnectOptions ChargewireConnection::BuildConnectOptions(const ConnPropertyMap& raw, const DriverProfile& profile) {
  const auto p = NormalizeConnectionProperties(raw);
  chargewire::client::ConnectOptions o;
  o.host = Property(p, HOST, "localhost");
  const auto port = Property(p, PORT, std::to_string(DefaultPortForHost(profile, o.host)));
  size_t used = 0;
  unsigned long n = 0;
  try { n = std::stoul(port, &used); } catch (...) { n = 0; }
  if (used != port.size() || n == 0 || n > 65535) throw DriverException("Invalid port: it must be a number from 1 to 65535", "HY024");
  o.port = static_cast<uint16_t>(n);
  o.base_path = Property(p, "basePath", "/chargewire");
  if (o.base_path.empty() || o.base_path[0] != '/' || o.base_path.find_first_of("?#\r\n") != std::string::npos)
    throw DriverException("basePath must be an absolute URL path", "HY024");
  o.tls.enabled = AsBool(p, USE_ENCRYPTION).value_or(true);
  o.tls.skip_verify = AsBool(p, DISABLE_CERTIFICATE_VERIFICATION).value_or(false);
  o.tls.root_certs_file = Property(p, TRUSTED_CERTS);
  o.tls.cert_file = Property(p, "clientCertificate");
  o.tls.key_file = Property(p, "clientKey");
  o.user_agent = profile.user_agent;
  // ResumeTimeout: how long a request the server answers server_resuming (a stopped server
  // starting again) is sent again, in whole seconds; 0 turns the retry off.
  o.resume_timeout = std::chrono::seconds(Seconds(p, RESUME_TIMEOUT, "600", "no retry"));
  // A server that is stopped (its stand-in's discovery says so, spec §11.2) is not signed in
  // to at connect: the first statement, metadata call or transaction does it, and starts the
  // server. A pool opening or checking connections starts nothing.
  o.connect_lazily_when_stopped = true;
  return o;
}
uint32_t ChargewireConnection::LoginTimeoutSeconds(const ConnPropertyMap& properties) {
  // The LoginTimeout property wins: some programs set the attribute on every connection (.NET
  // to 15 s), and a person can only reach the connection string.
  if (properties.find(LOGIN_TIMEOUT_SECONDS) != properties.end())
    return static_cast<uint32_t>(Seconds(properties, LOGIN_TIMEOUT_SECONDS, "", "no limit"));
  return boost::get<uint32_t>(*GetAttribute(LOGIN_TIMEOUT));
}
void ChargewireConnection::Connect(const ConnPropertyMap& raw, std::vector<std::string>& missing_attr) {
  // First, so that a connection that fails names a misspelled option too.
  std::set<std::string> warned;
  for (const auto& [name, value] : raw) {
    if (auto warning = UnknownOptionWarning(name); warning && warned.insert(*warning).second)
      diagnostics_.AddWarning(std::move(*warning), "01S00", odbcabstraction::ODBCErrorCodes_GENERAL_WARNING);
  }
  const auto properties = NormalizeConnectionProperties(raw);
  try {
    if (properties.find(READ_ONLY) != properties.end()) {
      auto requested = AsBool(properties, READ_ONLY);
      if (!requested) throw DriverException("ReadOnly must be true or false", "HY024");
      if (read_only_ && !*requested) throw DriverException("a read-only connection cannot be made read-write", "25006");
      read_only_ = *requested;
    }
    auto options = BuildConnectOptions(properties);
    // The login timeout bounds reaching the server: connecting, the TLS handshake and its first
    // answer. Each try of a sign-in or a new session has that long, or min_sign_in_wait when it is
    // longer: a server that is known to be one may be resuming or busy. ResumeTimeout bounds the retries, and oauthTimeoutSeconds a person's browser sign-in.
    if (const auto timeout = LoginTimeoutSeconds(properties); timeout > 0) {
      options.connect_timeout = options.login_timeout = std::chrono::seconds(timeout);
      options.min_sign_in_wait = min_sign_in_wait;
    } else {
      options.connect_timeout = std::chrono::hours(24 * 365);  // the client library's 0 is no time at all
    }
    ConnectionTarget target;
    target.host = options.host;
    target.port = options.port;
    target.tls = options.tls.enabled;
    target.base_path = options.base_path;
    if (!options.tls.skip_verify) target.trusted_certs = options.tls.root_certs_file;
    target.client_certificate = options.tls.cert_file;
    target.client_key = options.tls.key_file;
    target.from_uri = properties.find("uri") != properties.end();
    const auto uri = Property(properties, "uri");
    target.host_in_doubt = uri.find('@') != std::string::npos || boost::algorithm::icontains(uri, "%40");
    for (const auto& name : {PWD, PASSWORD, TOKEN}) {
      const auto secret = Property(properties, name);
      if (secret.empty()) continue;
      target.secrets.push_back(secret);
      // A server may repeat only the line, or the part without white space, that it took for all of it.
      std::vector<std::string> lines;
      boost::algorithm::split(lines, secret, boost::algorithm::is_any_of("\r\n"));
      for (auto& line : lines) {
        boost::algorithm::trim(line);
        if (line != secret && !line.empty()) target.secrets.push_back(line);
      }
    }
    if (auto problem = HostProblem(target)) throw DriverException(*problem, "08S01");
    std::unique_ptr<chargewire::client::Client> client;
    try {
      client = std::make_unique<chargewire::client::Client>(options);
    } catch (const chargewire::client::Error& e) {
      if (auto problem = TlsFileProblem(target)) throw DriverException(*problem);
      throw DriverException("Cannot set up TLS for " + target.Origin() + ": " + CleanText(e.detail(), target));
    }
    const auto user = Property(properties, UID, Property(properties, USER_ID, Property(properties, USER)));
    const auto password = Property(properties, PWD, Property(properties, PASSWORD));
    const auto auth = boost::algorithm::to_lower_copy(Property(properties, AUTH_TYPE, "basic"));
    target.auth_type = auth;
    target.gave_user = !user.empty();
    target.gave_password = !password.empty();
    target.gave_token = !Property(properties, TOKEN).empty();
    auto health = std::make_shared<SessionHealth>();
    health->explain = [target](const chargewire::client::Error& e) { return ExplainConnectionError(e, target); };
    health->clean = [target](const std::string& text) { return CleanText(text, target); };
    // Whether the client library renews the token by itself: a password or certificate sign-in.
    bool renewable = false;
    ThrowChargewireErrors([&] {
      if (auth == "token" || auth == "access_token") {
        const auto token = HeaderToken(properties);
        if (token.empty()) throw DriverException("token is required for authType=token", "28000");
        client->SetAccessToken(token);
      } else if (auth == "token_exchange") {
        auto token = Property(properties, TOKEN);
        if (token.empty()) throw DriverException("token is required for authType=access_token", "28000");
        client->SignInWithToken(token);
      } else if (auth == "basic" || auth == "password") {
        if (const auto token = HeaderToken(properties); !token.empty()) client->SetAccessToken(token);
        else { client->SignInWithPassword(user, password); renewable = true; }
      } else if (auth == "client_certificate" || auth == "mtls") {
        client->SignInWithClientCertificate();
        renewable = true;
      } else if (auth == "external") {
        const auto seconds = AsInt32(1, properties, "oauthTimeoutSeconds").value_or(300);
        client->SignInWithBrowser([&](const std::string& url) { OpenBrowser(url, Property(properties, "oauthBrowser")); }, std::chrono::seconds(seconds));
      } else throw DriverException("Unsupported authType: use basic, token, token_exchange, client_certificate or external", "HY024");
    }, health.get());
    boost::json::object session_options;
    if (read_only_) session_options["read_only"] = true;
    if (!Property(properties, DEFAULT_CATALOG).empty()) session_options["catalog"] = Property(properties, DEFAULT_CATALOG);
    if (!Property(properties, "defaultSchema").empty()) session_options["schema"] = Property(properties, "defaultSchema");
    sql_client_ = std::make_unique<ChargewireClient>(std::move(client), session_options, renewable, health);
    closed_ = false;
    transaction_ = Transaction("");
    info_.SetProperty(SQL_USER_NAME, user);
    attribute_[CONNECTION_DEAD] = static_cast<uint32_t>(SQL_FALSE);
    attribute_[CURRENT_CATALOG] = Property(properties, DEFAULT_CATALOG);
    PopulateMetadataSettings(properties);
    PopulateCallOptions(properties);
    call_options_.query_tag = Property(properties, "queryTag");
    for (const auto& name : {"queryTag", "sessionTag"}) {
      const auto value = Property(properties, name);
      if (value.empty()) continue;
      boost::system::error_code ec;
      const auto tag = boost::json::parse(value, ec);
      if (ec || !tag.is_object()) throw DriverException(std::string(name) + " must be a JSON object", "HY024");
    }
    // A product's session settings go on the session as it opens: at connect, or, connected
    // lazily to a stopped server, just before the first request that does work (setting them
    // now would sign in and start the server).
    if (sql_client_->waiting_for_work()) {
      target.answered = true;
      health->explain = [target](const chargewire::client::Error& e) { return ExplainConnectionError(e, target); };
      sql_client_->BeforeFirstWork([this, properties] { InitializeSession(*sql_client_, properties, call_options_); });
    } else {
      InitializeSession(*sql_client_, properties, call_options_);
    }
  } catch (...) {
    closed_ = true;
    attribute_[CONNECTION_DEAD] = static_cast<uint32_t>(SQL_TRUE);
    sql_client_.reset();
    throw;
  }
}

void ChargewireConnection::PopulateMetadataSettings(const Connection::ConnPropertyMap &conn_property_map) {
  metadata_settings_.string_column_length_ = GetStringColumnLength(conn_property_map);
  metadata_settings_.use_wide_char_ = GetUseWideChar(conn_property_map);
  metadata_settings_.use_extended_flightsql_buffer_ = GetUseExtendedFlightSQLBuffer(conn_property_map);
  metadata_settings_.chunk_buffer_capacity_ = GetChunkBufferCapacity(conn_property_map);
  metadata_settings_.hide_sql_tables_listing_ = GetHideSQLTablesListing(conn_property_map);
}

boost::optional<int32_t> ChargewireConnection::GetStringColumnLength(const Connection::ConnPropertyMap &conn_property_map) {
  const int32_t min_string_column_length = 1;

  try {
    return AsInt32(min_string_column_length, conn_property_map, ChargewireConnection::STRING_COLUMN_LENGTH);
  } catch (const std::exception& e) {
    diagnostics_.AddWarning(
            std::string("Invalid value for connection property " + ChargewireConnection::STRING_COLUMN_LENGTH +
                        ". Please ensure it has a valid numeric value. Message: " + e.what()),
            "01000", odbcabstraction::ODBCErrorCodes_GENERAL_WARNING);
  }

  return boost::none;
}

bool ChargewireConnection::GetUseExtendedFlightSQLBuffer(const ConnPropertyMap &connPropertyMap) {
  bool default_value = false;
  return AsBool(connPropertyMap, ChargewireConnection::USE_EXTENDED_FLIGHTSQL_BUFFER).value_or(default_value);
}

bool ChargewireConnection::GetUseWideChar(const ConnPropertyMap &connPropertyMap) {
  #if defined _WIN32 || defined _WIN64
  // Windows should use wide chars by default
  bool default_value = true;
  #else
  // Mac and Linux should not use wide chars by default
  bool default_value = false;
#endif
  return AsBool(connPropertyMap, ChargewireConnection::USE_WIDE_CHAR).value_or(default_value);
}

size_t ChargewireConnection::GetChunkBufferCapacity(const ConnPropertyMap &connPropertyMap) {
  size_t default_value = 5;
  try {
    return AsInt32(1, connPropertyMap, ChargewireConnection::CHUNK_BUFFER_CAPACITY).value_or(default_value);
  } catch (const std::exception& e) {
    diagnostics_.AddWarning(
            std::string("Invalid value for connection property " + ChargewireConnection::CHUNK_BUFFER_CAPACITY +
                        ". Please ensure it has a valid numeric value. Message: " + e.what()),
            "01000", odbcabstraction::ODBCErrorCodes_GENERAL_WARNING);
  }

  return default_value;
}

bool ChargewireConnection::GetHideSQLTablesListing(const ConnPropertyMap &connPropertyMap) {
  bool default_value = false;
  return AsBool(connPropertyMap, ChargewireConnection::HIDE_SQL_TABLES_LISTING).value_or(default_value);
}

bool ChargewireConnection::GetSendPingFrame(const ConnPropertyMap &connPropertyMap) {
  bool default_value = false;
  return AsBool(connPropertyMap, ChargewireConnection::SEND_PING_FRAME).value_or(default_value);
}

boost::optional<int> ChargewireConnection::GetPingFrameIntervalMilliseconds(const ConnPropertyMap &connPropertyMap) {
  const int min_ping_frame_interval = 1000;

  try {
    return AsInt32(min_ping_frame_interval, connPropertyMap, ChargewireConnection::PING_FRAME_INTERVAL_MS);
  } catch (const std::exception& e) {
    return boost::none;
  }
}

boost::optional<int> ChargewireConnection::GetPingFrameTimeoutMilliseconds(const ConnPropertyMap &connPropertyMap) {
  const int min_ping_frame_timeout = 1000;

  try {
    return AsInt32(min_ping_frame_timeout, connPropertyMap, ChargewireConnection::PING_FRAME_TIMEOUT_MS);
  } catch (const std::exception& e) {
    return boost::none;
  }
}

boost::optional<int> ChargewireConnection::GetMaxPingsWithoutData(const ConnPropertyMap &connPropertyMap) {
  const int min_max_pings_without_data = 0;

  try {
    return AsInt32(min_max_pings_without_data, connPropertyMap, ChargewireConnection::MAX_PINGS_WITHOUT_DATA);
  } catch (const std::exception& e) {
    return boost::none;
  }
}

const CallOptions &
ChargewireConnection::PopulateCallOptions(const ConnPropertyMap &props) {
  // Set CONNECTION_TIMEOUT attribute or LOGIN_TIMEOUT depending on if this
  // is the first request.
  const boost::optional<Connection::Attribute> connection_timeout = closed_ ?
      GetAttribute(LOGIN_TIMEOUT) : GetAttribute(CONNECTION_TIMEOUT);
  if (connection_timeout && boost::get<uint32_t>(*connection_timeout) > 0) {
    call_options_.timeout =
        TimeoutDuration{static_cast<double>(boost::get<uint32_t>(*connection_timeout))};
  }

  for (auto prop : props) {
    // Not a header name: with a space (Connect warns about options that are not known).
    if (BUILT_IN_PROPERTIES.count(prop.first) != 0 || prop.first.find(' ') != std::string::npos) {
      continue;
    }

    // Note: header names must be lower case for gRPC.
    // gRPC will crash if they are not lower-case.
    std::string key_lc = boost::algorithm::to_lower_copy(prop.first);
    call_options_.headers.emplace_back(std::make_pair(key_lc, prop.second));
  }

  return call_options_;
}

void ChargewireConnection::BeginClose() {
  if (sql_client_) sql_client_->BeginClose();
}

void ChargewireConnection::Close() {
  if (sql_client_) {
    // Closing a Chargewire session rolls back an uncommitted transaction.
    try { sql_client_->Close(); } catch (...) { sql_client_.reset(); closed_ = true; throw; }
    sql_client_.reset();
  }
  transaction_ = Transaction("");
  closed_ = true;
  attribute_[CONNECTION_DEAD] = static_cast<uint32_t>(SQL_TRUE);
}

void ChargewireConnection::SetAutoCommit(bool autocommit) {
  if (autocommit == autocommit_) {
    return; // No change
  }

  // Switching OFF → ON: implicitly commit any open transaction
  if (autocommit && transaction_.is_valid()) {
    ThrowIfNotOK(sql_client_->Commit(call_options_, transaction_));
    transaction_ = Transaction("");
  }

  autocommit_ = autocommit;
}

bool ChargewireConnection::GetAutoCommit() const {
  return autocommit_;
}

void ChargewireConnection::EndTransaction(bool commit) {
  if (!transaction_.is_valid()) {
    // No active transaction — nothing to do (ODBC spec allows this)
    return;
  }

  if (commit) {
    ThrowIfNotOK(sql_client_->Commit(call_options_, transaction_));
  } else {
    ThrowIfNotOK(sql_client_->Rollback(call_options_, transaction_));
  }
  transaction_ = Transaction("");
}

const Transaction& ChargewireConnection::GetCurrentTransaction() const {
  return transaction_;
}

void ChargewireConnection::EnsureTransaction() {
  if (autocommit_ || transaction_.is_valid()) {
    return; // Autocommit mode or transaction already active
  }

  auto result = sql_client_->BeginTransaction(call_options_);
  ThrowIfNotOK(result.status());
  transaction_ = std::move(result).ValueUnsafe();
}

std::shared_ptr<Statement> ChargewireConnection::CreateStatement() {
  return std::shared_ptr<Statement>(
      new ChargewireStatement(
              diagnostics_,
              *sql_client_,
              call_options_,
              metadata_settings_,
              *this
              )
      );
}

bool ChargewireConnection::SetAttribute(Connection::AttributeId attribute,
                                       const Connection::Attribute &value) {
  switch (attribute) {
  case ACCESS_MODE: {
    const auto mode = boost::get<uint32_t>(value);
    if (mode != SQL_MODE_READ_ONLY && mode != SQL_MODE_READ_WRITE)
      throw DriverException("Invalid access mode", "HY024");
    const bool requested = mode == SQL_MODE_READ_ONLY;
    if (read_only_ && !requested)
      throw DriverException("a read-only connection cannot be made read-write", "25006");
    if (sql_client_) sql_client_->SetReadOnly(requested);
    read_only_ = requested;
    return true;
  }
  case PACKET_SIZE:
    return CheckIfSetToOnlyValidValue(value, static_cast<uint32_t>(0));
  case CURRENT_CATALOG:
    if (sql_client_) ThrowIfNotOK(sql_client_->ExecuteUpdate(call_options_, "USE " + QuoteIdentifier(boost::get<std::string>(value))).status());
    attribute_[attribute] = value;
    return true;
  default:
    attribute_[attribute] = value;
    return true;
  }
}

boost::optional<Connection::Attribute>
ChargewireConnection::GetAttribute(Connection::AttributeId attribute) {
  switch (attribute) {
  case ACCESS_MODE:
    if (sql_client_) read_only_ = sql_client_->GetReadOnly();
    return boost::make_optional(Attribute(static_cast<uint32_t>(read_only_ ? SQL_MODE_READ_ONLY : SQL_MODE_READ_WRITE)));
  case PACKET_SIZE:
    return boost::make_optional(Attribute(static_cast<uint32_t>(0)));
  case CONNECTION_DEAD:
    // Answered from what the connection already knows; asking sends nothing (no sign-in, no
    // session). The server ended or forgot this connection's session (spec §5.6), or refused a
    // token the driver can't replace (TokenRefusal). The driver does not replace either, so
    // the connection is dead and a pool must discard it.
    if (sql_client_ && sql_client_->session_lost()) {
      return boost::make_optional(Attribute(static_cast<uint32_t>(SQL_TRUE)));
    }
    [[fallthrough]];
  default:
    const auto &it = attribute_.find(attribute);
    return boost::make_optional(it != attribute_.end(), it->second);
  }
}

Connection::Info ChargewireConnection::GetInfo(uint16_t info_type) {
  auto result = info_.GetInfo(info_type);
  if (info_type == SQL_DBMS_NAME || info_type == SQL_SERVER_NAME) {
    // Update the database component reported in error messages.
    // We do this lazily for performance reasons.
    diagnostics_.SetDataSourceComponent(boost::get<std::string>(result));
  }
  return result;
}

ChargewireConnection::ChargewireConnection(OdbcVersion odbc_version, const std::string &driver_version)
    : diagnostics_("GizmoData", GetDriverProfile().product, odbc_version),
      odbc_version_(odbc_version), info_(call_options_, sql_client_, driver_version),
      closed_(true) {
  attribute_[CONNECTION_DEAD] = static_cast<uint32_t>(SQL_TRUE);
  attribute_[LOGIN_TIMEOUT] = static_cast<uint32_t>(30);  // unless the application sets it
  attribute_[CONNECTION_TIMEOUT] = static_cast<uint32_t>(0);
  attribute_[CURRENT_CATALOG] = "";
}
odbcabstraction::Diagnostics &ChargewireConnection::GetDiagnostics() {
  return diagnostics_;
}

void ChargewireConnection::SetClosed(bool is_closed) {
  closed_ = is_closed;
}

} // namespace chargewire
} // namespace driver
