// Copyright (C) 2026 GizmoData LLC. Apache-2.0.
#include "connection_failures.h"

#include "chargewire_connection.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/algorithm/string.hpp>

namespace driver::chargewire_odbc {
namespace {

using chargewire::client::Error;
using chargewire::client::Failure;
using Names = std::set<std::string, odbcabstraction::CaseInsensitiveComparator>;

const char* const kUnencrypted = "useEncryption=false (the password is then sent unencrypted)";

// One line of printable text, of a sensible length: what a server sends ends up in a dialog.
std::string OneLine(std::string text) {
  for (char& c : text) {
    if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) c = ' ';
  }
  boost::algorithm::trim(text);
  constexpr size_t kMost = 1000;
  if (text.size() > kMost) {
    size_t end = kMost;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) end--;  // whole UTF-8 characters
    text = text.substr(0, end) + "...";
  }
  return text;
}

// A path or name for a message. A key or certificate pasted in its place is not repeated.
bool IsPemText(const std::string& value) {
  return value.find("-----BEGIN") != std::string::npos || value.find('\n') != std::string::npos;
}

std::string Technical(const Error& error) {
  const auto words = OneLine(error.technical());
  return words.empty() ? "" : " [" + words + "]";
}

// "set useEncryption=true", saying what it overrides when the address came from a uri.
std::string EncryptionOn(const ConnectionTarget& target) {
  return std::string("set useEncryption=true") + (target.from_uri ? " (it overrides the uri)" : "");
}

std::string CertificateFailure(const Error& error, const ConnectionTarget& target) {
  const std::string start = "TLS failure with " + target.Origin() + ": the server's certificate ";
  switch (error.failure()) {
    case Failure::kCertificateExpired:
      return "TLS failure with " + target.Origin() + ": the server's certificate, or a CA certificate it relies on, "
             "has expired. Renew it on the server." + Technical(error);
    case Failure::kCertificateNotYetValid:
      return "TLS failure with " + target.Origin() + ": the server's certificate, or a CA certificate it relies on, "
             "is not valid yet. Check the clocks of this computer and the server." + Technical(error);
    case Failure::kCertificateWrongName:
      return start + "is not for " + OneLine(target.host) + ". Set host to a name the certificate is for." + Technical(error);
    case Failure::kCertificateUntrusted:
      if (target.trusted_certs.empty()) {
        return start + "is not trusted. If the server uses a private CA or a self-signed certificate, set trustedCerts to "
               "a PEM file with the CA certificate that signed it (for a self-signed certificate, the certificate itself)." +
               Technical(error);
      }
      return start + "is not trusted: trustedCerts (" + OneLine(target.trusted_certs) + ") does not have the CA certificate "
             "that signed it. If you trust this server, set trustedCerts to a PEM file with that CA certificate (for a "
             "self-signed certificate, the certificate itself)." + Technical(error);
    default:
      return start + "was refused." + Technical(error);
  }
}

// A TLS alert: the server refused this client, during the handshake or, with TLS 1.3, just after.
std::optional<std::string> ClientCertificateFailure(const Error& error, const ConnectionTarget& target) {
  const std::string& words = error.technical().empty() ? error.detail() : error.technical();
  if (!target.tls || words.find("alert") == std::string::npos) return std::nullopt;
  if (target.client_certificate.empty()) {
    if (words.find("certificate required") == std::string::npos) return std::nullopt;
    return "TLS failure with " + target.Origin() + ": the server requires a client certificate. Set clientCertificate and "
           "clientKey to its PEM files." + Technical(error);
  }
  if (words.find("certificate") == std::string::npos && words.find("unknown ca") == std::string::npos) return std::nullopt;
  return "TLS failure with " + target.Origin() + ": the server refused this connection's client certificate "
         "(clientCertificate). Check that it is current and signed by a CA the server trusts." + Technical(error);
}

std::string AnotherServer(const Error& error, const ConnectionTarget& target) {
  const std::string status = "HTTP " + std::to_string(error.status());
  if (error.status() == 502 || error.status() == 503 || error.status() == 504) {
    return target.Origin() + " answered " + status + ", but not as a Chargewire server does: the answer may come from a "
           "proxy or load balancer whose server is down or still starting. Check that the server is running, and the "
           "host and port.";
  }
  std::string message = target.Origin() + " answered, but not as a Chargewire server does (" + status + "). Check the host and port";
  if (target.base_path != "/chargewire") message += ", and basePath (" + OneLine(target.base_path) + ")";
  message += ".";
  // What HTTPS servers say to plain HTTP: 400, or a redirect to their https:// address.
  if (!target.tls && (error.status() == 400 || (error.status() >= 300 && error.status() < 400))) {
    message += " If the server uses TLS, " + EncryptionOn(target) + ".";
  }
  return message;
}

std::string WithServer(const Error& error, const ConnectionTarget& target) {
  std::string message = OneLine(error.detail());
  if (message.empty()) message = error.code();
  if (message.find(target.Origin()) == std::string::npos) message += " (server " + target.Origin() + ")";
  return message;
}

}  // namespace

std::string ConnectionTarget::Origin() const {
  const std::string name = OneLine(host);
  return std::string(tls ? "https://" : "http://") + (name.find(':') == std::string::npos ? name : "[" + name + "]") + ":" +
         std::to_string(port);
}

std::string ExplainConnectionError(const Error& error, const ConnectionTarget& target) {
  const std::string to = target.Origin();
  if (auto refused = ClientCertificateFailure(error, target)) return *refused;
  switch (error.failure()) {
    case Failure::kHostNotFound:
      return "Cannot connect to " + to + ": the host name " + OneLine(target.host) + " was not found. Check its spelling, and "
             "that this computer is on the network (or VPN) that knows it." + Technical(error);
    case Failure::kConnectFailed:
      return "Cannot connect to " + to + ": nothing accepted the connection. Check that the server is running, and that the "
             "host and port are right." + Technical(error);
    case Failure::kConnectTimedOut:
      return "Timed out connecting to " + to + ". Check the host and port, and that no firewall is in the way (LoginTimeout "
             "sets how many seconds the driver waits).";
    case Failure::kHandshakeTimedOut:
      return "Timed out connecting to " + to + ": something accepted the connection, but did not answer the TLS handshake. "
             "Check that the host and port are the server's; if the server runs without TLS, set " + kUnencrypted +
             ". LoginTimeout sets how many seconds the driver waits.";
    case Failure::kNoAnswer:
      if (target.tls || target.answered) {
        return "Timed out waiting for an answer from " + to + ". Check that the host and port are the server's (LoginTimeout "
               "sets how many seconds the driver waits).";
      }
      return "Timed out waiting for an answer from " + to + ": the server did not answer an unencrypted request. If it uses "
             "TLS, " + EncryptionOn(target) + "; otherwise check that the host and port are the server's. LoginTimeout sets "
             "how many seconds the driver waits.";
    case Failure::kNotTls:
      return "TLS failure with " + to + ": the server answered without TLS. Check the port; if the server is meant to run "
             "without TLS, set " + kUnencrypted + "." + Technical(error);
    case Failure::kHandshakeClosed:
      return "TLS failure with " + to + ": the server closed the connection during the TLS handshake. Check the host and "
             "port; if the server runs without TLS, set " + kUnencrypted + "." + Technical(error);
    case Failure::kCertificateUntrusted:
    case Failure::kCertificateExpired:
    case Failure::kCertificateNotYetValid:
    case Failure::kCertificateWrongName:
    case Failure::kCertificateRefused:
      return CertificateFailure(error, target);
    case Failure::kNoHttpAnswer:
      if (target.answered) return "The connection to " + to + " broke before the server's answer." + Technical(error);
      if (target.tls) {
        return "Connection to " + to + " failed: the server did not answer as a Chargewire server does. Check the host and "
               "port." + Technical(error);
      }
      return "Connection to " + to + " failed: the server did not answer an unencrypted request. If it uses TLS, " +
             EncryptionOn(target) + "; otherwise check the host and port." + Technical(error);
    case Failure::kNotChargewire:
      return AnotherServer(error, target);
    default:
      break;
  }
  // The server's own answer. It can't tell a missing password from a wrong one; the driver can.
  if (error.status() == 401 && (target.auth_type == "basic" || target.auth_type == "password") &&
      (!target.gave_user || !target.gave_password)) {
    const char* missing = target.gave_user ? "no password was given (set pwd)"
                          : target.gave_password ? "no user name was given (set uid)"
                                                 : "no user name or password was given (set uid and pwd)";
    return "Sign-in to " + to + " failed: " + missing + ". The server's answer: " + OneLine(error.detail());
  }
  return WithServer(error, target);
}

std::optional<std::string> TlsFileProblem(const ConnectionTarget& target) {
  if (!target.tls) return std::nullopt;
  if (target.client_certificate.empty() != target.client_key.empty()) {
    const bool key = target.client_key.empty();
    return "Cannot set up TLS for " + target.Origin() + ": " + (key ? "clientCertificate" : "clientKey") + " is set but " +
           (key ? "clientKey" : "clientCertificate") + " is not. A client certificate needs both, as PEM files.";
  }
  struct File {
    const char* option;
    const std::string& path;
    const char* holds;
    const char* marker;
  };
  for (const auto& [option, path, holds, marker] :
       {File{"trustedCerts", target.trusted_certs, "certificates", "CERTIFICATE-----"},
        File{"clientCertificate", target.client_certificate, "a certificate", "CERTIFICATE-----"},
        File{"clientKey", target.client_key, "a private key", "PRIVATE KEY-----"}}) {
    if (path.empty()) continue;
    const std::string start = "Cannot set up TLS for " + target.Origin() + ": ";
    if (IsPemText(path)) return start + option + " must be the path of a PEM file, not the text of one.";
    const std::string named = start + "the " + option + " file " + OneLine(path) + " ";
    std::error_code ec;
    const auto status = std::filesystem::status(path, ec);
    if (status.type() == std::filesystem::file_type::not_found) return named + "does not exist.";
    if (std::filesystem::is_directory(status)) return named + "is a folder; it must be a PEM file.";
    std::ifstream file(path, std::ios::binary);
    if (!file) return named + "cannot be read. Check its permissions.";
    std::string text(1 << 20, '\0');
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<size_t>(file.gcount()));
    if (text.find(marker) == std::string::npos) return named + "is not a PEM file with " + holds + ".";
  }
  return std::nullopt;
}

// ---- Connection options ----

namespace {

const Names& KnownOptions() {
  using C = ChargewireConnection;
  static const Names names = {
      C::DSN, C::DRIVER, C::HOST, C::PORT, C::USER, C::USER_ID, C::UID, C::PASSWORD, C::PWD, C::TOKEN, C::USE_ENCRYPTION,
      C::DISABLE_CERTIFICATE_VERIFICATION, C::TRUSTED_CERTS, C::USE_SYSTEM_TRUST_STORE, C::STRING_COLUMN_LENGTH,
      C::USE_WIDE_CHAR, C::USE_EXTENDED_FLIGHTSQL_BUFFER, C::CHUNK_BUFFER_CAPACITY, C::HIDE_SQL_TABLES_LISTING, C::AUTH_TYPE,
      C::OAUTH_SERVER_PORT, C::SEND_PING_FRAME, C::PING_FRAME_INTERVAL_MS, C::PING_FRAME_TIMEOUT_MS, C::MAX_PINGS_WITHOUT_DATA,
      C::DEFAULT_CATALOG, C::RESUME_TIMEOUT, C::LOGIN_TIMEOUT_SECONDS, C::READ_ONLY,
      "uri", "basePath", "clientCertificate", "clientKey", "defaultSchema", "queryTag", "sessionTag", "oauthTimeoutSeconds",
      "oauthBrowser"};
  return names;
}

// Keywords that mean something to a driver manager or a tool, not to a driver, and that reach
// this driver through no mistake of the person connecting.
const Names& ForeignOptions() {
  static const Names names = {
      // The ODBC API's own, and DSN entries of the Windows, unixODBC and iODBC managers.
      "FILEDSN", "SAVEFILE", "Description", "Setup", "Trace", "TraceFile", "TraceLibrary", "Debug", "DebugFile", "Threading",
      "FileUsage", "UsageCount", "CPTimeout", "CPReuse", "CPTimeToLive", "DontDLClose", "FakeUnicode", "IconvEncoding",
      "DisableGetFunctions", "DriverUnicodeType", "DriverODBCVer", "DMEnvAttr", "DMConnAttr", "DMStmtAttr", "DriverManagerEncoding",
      "TranslationDLL", "TranslationName", "TranslationOption", "TranslationSharedLibrary", "LastUser", "ODBC",
      // Excel, Access and MS Query.
      "APP", "WSID", "Trusted_Connection", "LANGUAGE", "Network", "Address", "Regional", "QuotedId", "AnsiNPW", "AutoTranslate",
      "QueryLog_On", "QueryLogFile", "QueryLogTime", "StatsLog_On", "StatsLogFile", "MARS_Connection", "MultipleActiveResultSets",
      "ApplicationIntent", "DBQ", "DefaultDir", "DriverId", "FIL", "MaxBufferSize", "PageTimeout", "TABLE",
      // OLE DB (ADO, Excel's connection wizard, Analysis Services) through MSDASQL.
      "Provider", "Data Source", "Location", "Extended Properties", "Persist Security Info", "Persist Encrypted", "Mode",
      "Integrated Security", "Connect Timeout", "Connection Timeout", "General Timeout", "Locale Identifier", "Prompt",
      "Window Handle", "OLE DB Services", "Asynchronous Processing", "Impersonation Level", "Protection Level",
      "Mask Password", "Encrypt Password", "Cache Authentication", "Bind Flags", "Lock Owner", "Auto Translate", "Packet Size",
      "Workstation ID", "Application Name", "Use Procedure for Prepare", "Use Encryption for Data",
      "Tag with column collation when possible", "Current Language", "Initial File Name", "Replication server name connect option"};
  return names;
}

// What other drivers and programs call options this driver has.
const std::map<std::string, std::string, odbcabstraction::CaseInsensitiveComparator>& Aliases() {
  static const std::map<std::string, std::string, odbcabstraction::CaseInsensitiveComparator> aliases = {
      {"server", "host"}, {"servername", "host"}, {"hostname", "host"}, {"serverport", "port"}, {"portnumber", "port"},
      {"database", "defaultCatalog"}, {"dbname", "defaultCatalog"}, {"db", "defaultCatalog"}, {"catalog", "defaultCatalog"},
      {"initial catalog", "defaultCatalog"}, {"schema", "defaultSchema"}, {"currentschema", "defaultSchema"},
      {"username", "uid"}, {"userid", "uid"}, {"login", "uid"}, {"pass", "pwd"}, {"passwd", "pwd"},
      {"accesstoken", "token"}, {"access_token", "token"}, {"authmech", "authType"}, {"authentication", "authType"},
      {"ssl", "useEncryption"}, {"tls", "useEncryption"}, {"usessl", "useEncryption"}, {"usetls", "useEncryption"},
      {"encrypt", "useEncryption"}, {"sslmode", "useEncryption"},
      {"sslrootcert", "trustedCerts"}, {"tlsrootcerts", "trustedCerts"}, {"cacert", "trustedCerts"}, {"cafile", "trustedCerts"},
      {"sslcert", "clientCertificate"}, {"tlscert", "clientCertificate"}, {"sslkey", "clientKey"}, {"tlskey", "clientKey"},
      {"tlsskipverify", "disableCertificateVerification"}, {"trustservercertificate", "disableCertificateVerification"},
      {"timeout", "LoginTimeout"}, {"connecttimeout", "LoginTimeout"}, {"connectiontimeout", "LoginTimeout"},
      {"connect_timeout", "LoginTimeout"}, {"url", "uri"}, {"path", "basePath"}};
  return aliases;
}

size_t EditDistance(std::string_view a, std::string_view b) {
  std::vector<size_t> row(b.size() + 1);
  for (size_t j = 0; j <= b.size(); j++) row[j] = j;
  for (size_t i = 1; i <= a.size(); i++) {
    size_t diagonal = row[0];
    row[0] = i;
    for (size_t j = 1; j <= b.size(); j++) {
      const size_t above = row[j];
      row[j] = std::min({above + 1, row[j - 1] + 1, diagonal + (a[i - 1] == b[j - 1] ? 0 : 1)});
      diagonal = above;
    }
  }
  return row[b.size()];
}

std::string Suggestion(const std::string& name) {
  if (const auto alias = Aliases().find(name); alias != Aliases().end()) return alias->second;
  std::string plain = boost::algorithm::to_lower_copy(name);
  std::erase_if(plain, [](char c) { return c == '_' || c == '-' || c == ' '; });
  if (const auto alias = Aliases().find(plain); alias != Aliases().end()) return alias->second;
  std::string best;
  size_t distance = std::max<size_t>(1, std::min<size_t>(3, plain.size() / 3)) + 1;
  for (const auto& known : KnownOptions()) {
    const size_t d = EditDistance(plain, boost::algorithm::to_lower_copy(known));
    if (d < distance) {
      best = known;
      distance = d;
    }
  }
  return best;
}

}  // namespace

bool IsConnectionOption(const std::string& name) { return KnownOptions().count(name) != 0; }

std::optional<std::string> UnknownOptionWarning(const std::string& name) {
  if (IsConnectionOption(name) || ForeignOptions().count(name) != 0) return std::nullopt;
  // A password with an unbraced ';' leaves its rest behind as a "name": show only what can be one.
  const bool nameable = name.size() <= 64 && std::all_of(name.begin(), name.end(), [](unsigned char c) {
    return (c < 0x80 && std::isalnum(c)) || c == '_' || c == '-' || c == '.' || c == ' ';
  });
  if (!nameable) {
    return "An unknown connection option was ignored. A value that contains ; or { must be in braces: name={value}.";
  }
  std::string message = "The connection option " + name + " is not known and was ignored.";
  if (const auto meant = Suggestion(name); !meant.empty()) message += " Did you mean " + meant + "?";
  return message;
}

}  // namespace driver::chargewire_odbc
