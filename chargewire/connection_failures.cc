// Copyright (C) 2026 GizmoData LLC. Apache-2.0.
#include "connection_failures.h"

#include "chargewire_connection.h"

#include <odbcabstraction/platform.h>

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
#include <boost/asio/ip/address.hpp>

namespace driver::chargewire_odbc {
namespace {

using chargewire::client::Error;
using chargewire::client::Failure;
using Names = std::set<std::string, odbcabstraction::CaseInsensitiveComparator>;

const char* const kUnencrypted = "useEncryption=false (the password is then sent unencrypted)";
const char* const kAllCas = "a PEM file with the CA certificate that signed it and every CA certificate above that one, up to "
                            "the root (for a self-signed certificate, the certificate itself)";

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

// Text that a person pasted from a PEM file, or a URL's worth of something else.
bool IsPemText(const std::string& value) {
  return value.find("-----") != std::string::npos || value.find_first_of("\r\n") != std::string::npos;
}

// The driver's strings are UTF-8; on Windows a path made from a std::string would be read in the
// system's code page instead.
std::filesystem::path PathOf(const std::string& value) {
  try {
    return std::filesystem::path(std::u8string(value.begin(), value.end()));
  } catch (const std::exception&) {
    return std::filesystem::path(value);
  }
}

// Whether a value given where a path belongs can be repeated: it exists, or it clearly looks like
// a path. Not the text of a key, which has '/' in it too, nor a URL or anything with an '@'.
bool ShowsPath(const std::string& value) {
  std::error_code ec;
  try {
    if (std::filesystem::exists(PathOf(value), ec) && !ec) return true;
  } catch (const std::exception&) {
  }
  if (IsPemText(value) || value.size() > 1024 || value.find("://") != std::string::npos ||
      value.find_first_of("@+=;?#") != std::string::npos) {
    return false;
  }
  size_t longest = 0;
  size_t start = 0;
  while (start <= value.size()) {
    const size_t end = std::min(value.find_first_of("/\\", start), value.size());
    // A name with no '.', '-', '_' or ' ' in it and this long is no name.
    if (value.find_first_of(".-_ ", start) >= end) longest = std::max(longest, end - start);
    start = end + 1;
  }
  if (longest > 32) return false;
  const auto lower = boost::algorithm::to_lower_copy(value);
  for (const auto* ending : {".pem", ".crt", ".cer", ".key", ".ca", ".der", ".p12", ".pfx"}) {
    if (lower.ends_with(ending)) return true;
  }
  return value.starts_with('/') || value.starts_with("./") || value.starts_with("../") || value.starts_with("~/") ||
         value.starts_with("\\\\") ||
         (value.size() > 2 && std::isalpha(static_cast<unsigned char>(value[0])) && value[1] == ':' && (value[2] == '\\' || value[2] == '/'));
}

std::string PercentDecoded(const std::string& text) {
  const auto digit = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
  std::string out;
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] == '%' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
      out += static_cast<char>(digit(text[i + 1]) * 16 + digit(text[i + 2]));
      i += 2;
    } else {
      out += text[i];
    }
  }
  return out;
}

void Hide(std::string& text, const std::string& what, const char* instead) {
  if (what.size() >= 4) boost::algorithm::replace_all(text, what, instead);
}

// Whether `text` has `part` in it, in any case; a part of one or two characters as a word of its own.
bool Mentions(const std::string& text, const std::string& part) {
  if (part.empty()) return false;
  if (part.size() > 2) return boost::algorithm::icontains(text, part);
  std::vector<std::string> words;
  boost::algorithm::split(words, text, [](unsigned char c) { return c < 0x80 && !std::isalnum(c); });
  return std::any_of(words.begin(), words.end(), [&](const std::string& word) { return boost::iequals(word, part); });
}

// Whether `text` repeats any of an address that may hold a credential.
bool RepeatsDoubtfulAddress(const std::string& text, const ConnectionTarget& target) {
  if (target.ShowsHost()) return false;
  if (Mentions(text, target.host)) return true;
  if (!target.host_in_doubt) return false;  // the port and the path are options of their own
  if (Mentions(text, std::to_string(target.port))) return true;
  for (const auto& path : {target.base_path, PercentDecoded(target.base_path)}) {
    std::vector<std::string> parts;
    boost::algorithm::split(parts, path, boost::algorithm::is_any_of("/@"));
    if (path != "/chargewire" && std::any_of(parts.begin(), parts.end(), [&](const std::string& part) { return Mentions(text, part); })) return true;
  }
  return false;
}

// What a server, the client library or OpenSSL says, without what the user gave as a secret or by
// mistake in another option. Nothing when it repeats an address that is in doubt.
std::string Clean(std::string text, const ConnectionTarget& target) {
  if (RepeatsDoubtfulAddress(text, target)) return "";
  for (const auto& secret : target.secrets) Hide(text, secret, "***");
  for (const auto& path : {target.trusted_certs, target.client_certificate, target.client_key}) {
    if (!path.empty() && !ShowsPath(path)) Hide(text, path, "(path)");
  }
  return OneLine(std::move(text));
}

std::string Technical(const Error& error, const ConnectionTarget& target) {
  const auto words = Clean(error.technical(), target);
  return words.empty() ? "" : " [" + words + "]";
}

// "set useEncryption=true", saying what it overrides when the address came from a uri.
std::string EncryptionOn(const ConnectionTarget& target) {
  return std::string("set useEncryption=true") + (target.from_uri ? " (it overrides the uri)" : "");
}

// The host as a message names it.
std::string HostName(const ConnectionTarget& target) {
  if (target.ShowsHost()) return OneLine(target.host);
  return target.from_uri ? "the host in the uri" : "the host it was given";
}

// The start of a sentence: "The server answered".
std::string Capital(std::string text) {
  if (text.starts_with("the ")) text[0] = 'T';
  return text;
}

std::string CertificateFailure(const Error& error, const ConnectionTarget& target) {
  const std::string start = "TLS failure with " + target.Origin() + ": the server's certificate ";
  switch (error.failure()) {
    case Failure::kCertificateExpired:
      return "TLS failure with " + target.Origin() + ": the server's certificate, or a CA certificate it relies on, "
             "has expired. Renew it on the server." + Technical(error, target);
    case Failure::kCertificateNotYetValid:
      return "TLS failure with " + target.Origin() + ": the server's certificate, or a CA certificate it relies on, "
             "is not valid yet. Check the clocks of this computer and the server." + Technical(error, target);
    case Failure::kCertificateWrongName:
      if (error.technical().starts_with("it is for ")) {
        return start + "is not for " + HostName(target) + ". Set host to a name the certificate is for, or have the "
               "certificate issued again with this one among its subject alternative names." + Technical(error, target);
      }
      return start + "is not for " + HostName(target) + ". Have it issued again with this name among its subject "
             "alternative names." + Technical(error, target);
    case Failure::kCertificateNameNotListed:
      return start + "names " + HostName(target) + " only as its Common Name, which does not count for an IP address. Have "
             "it issued again with this address among its subject alternative names" +
             (target.ShowsHost() ? " (IP:" + OneLine(target.host) + ")" : std::string()) + ", or set "
             "host to a host name the certificate is for." + Technical(error, target);
    case Failure::kCertificateChainIncomplete:
      if (target.trusted_certs.empty()) {
        return start + "is not trusted: a CA certificate above the one that signed it is missing. Set trustedCerts to " + kAllCas +
               "." + Technical(error, target);
      }
      return start + "is not trusted: trustedCerts (" + OneLine(target.trusted_certs) + ") has a certificate of its chain, but "
             "not the CA certificate that signed that one. Add the missing CA certificates to the file, up to the root (the "
             "one signed by itself)." + Technical(error, target);
    case Failure::kCertificateUntrusted:
      if (target.trusted_certs.empty()) {
        return start + "is not trusted. If the server uses a private CA or a self-signed certificate, set trustedCerts to " +
               kAllCas + "." +
               Technical(error, target);
      }
      return start + "is not trusted: trustedCerts (" + OneLine(target.trusted_certs) + ") does not have the CA certificate "
             "that signed it. If you trust this server, set trustedCerts to " + kAllCas + "." + Technical(error, target);
    default:
      return start + "was refused." + Technical(error, target);
  }
}

std::string AnotherServer(const Error& error, const ConnectionTarget& target) {
  const std::string status = "HTTP " + std::to_string(error.status());
  if (error.status() == 502 || error.status() == 503 || error.status() == 504) {
    return Capital(target.Origin()) + " answered " + status + ", but not as a Chargewire server does: the answer may come from a "
           "proxy or load balancer whose server is down or still starting. Check that the server is running, and the "
           "host and port.";
  }
  std::string message = Capital(target.Origin()) + " answered, but not as a Chargewire server does (" + status + "). Check the host and port";
  if (target.base_path != "/chargewire") {
    // Shown when it is a plain path; a uri taken apart wrongly can leave a credential in it.
    const bool plain = !target.host_in_doubt && target.base_path.size() <= 100 &&
                       std::all_of(target.base_path.begin(), target.base_path.end(), [](unsigned char c) {
                         return (c < 0x80 && std::isalnum(c)) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~';
                       });
    message += ", and basePath" + (plain ? " (" + target.base_path + ")" : std::string());
  }
  message += ".";
  // What HTTPS servers say to plain HTTP: 400, or a redirect to their https:// address.
  if (!target.tls && (error.status() == 400 || (error.status() >= 300 && error.status() < 400))) {
    message += " If the server uses TLS, " + EncryptionOn(target) + ".";
  }
  return message;
}

std::string WithServer(const Error& error, const ConnectionTarget& target) {
  std::string message = Clean(error.detail(), target);
  if (message.empty()) message = Clean(error.code(), target);
  if (message.empty()) {
    message = error.status() == 0 ? "The connection to the server failed" : "The server refused the request (HTTP " + std::to_string(error.status()) + ")";
  }
  if (target.ShowsHost() && message.find(target.Origin()) == std::string::npos) message += " (server " + target.Origin() + ")";
  if (error.code() == "server_resuming") message += ". ResumeTimeout sets how many seconds the driver keeps trying.";
  return message;
}

std::string Explain(const Error& error, const ConnectionTarget& target);

std::string NotAHostName() {
  return "Cannot connect: host is not a host name. It takes only the name or address of the server, as in "
         "host=db.example.com: no https://, port, path, user name or password. Those have options of their own (port, "
         "useEncryption, basePath, uid, pwd), or give the whole address as uri.";
}

}  // namespace

bool ConnectionTarget::ShowsHost() const {
  if (host_in_doubt || host.empty() || host.size() > 253) return false;
  const std::string bare = host.front() == '[' && host.back() == ']' ? host.substr(1, host.size() - 2) : host;
  if (bare.find(':') != std::string::npos) {  // an IPv6 address, or user:password
    boost::system::error_code ec;
    boost::asio::ip::make_address(bare, ec);
    return !ec;
  }
  return std::all_of(host.begin(), host.end(), [](unsigned char c) {
    return c >= 0x80 || std::isalnum(c) || c == '.' || c == '-' || c == '_';
  });
}

std::optional<std::string> HostProblem(const ConnectionTarget& target) {
  if (target.host_in_doubt || target.ShowsHost() || target.host.find_first_of("@/\\?#: ") == std::string::npos) return std::nullopt;
  return NotAHostName();
}

std::string ConnectionTarget::Origin() const {
  if (!ShowsHost()) return "the server";
  const std::string name = host.find(':') == std::string::npos || host.front() == '[' ? host : "[" + host + "]";
  return std::string(tls ? "https://" : "http://") + name + ":" + std::to_string(port);
}

std::string CleanText(std::string text, const ConnectionTarget& target) { return Clean(std::move(text), target); }

std::string ExplainConnectionError(const Error& error, const ConnectionTarget& target) {
  std::string message = Explain(error, target);
  // A token copied with its line end makes a request that servers refuse, or hang up on.
  const bool broken = std::any_of(target.secrets.begin(), target.secrets.end(),
                                  [](const std::string& secret) { return secret.find_first_of("\r\n") != std::string::npos; });
  if (broken && ((error.status() >= 400 && error.status() < 500) || error.failure() == Failure::kNoHttpAnswer)) {
    if (!message.empty() && message.back() != '.' && message.back() != ']') message += '.';
    message += " The password or token has a line break in it: check that it was copied whole and alone.";
  }
  if (target.host_in_doubt && (error.failure() != Failure::kNone || error.status() == 0) && error.failure() != Failure::kHostNotFound) {
    message += " The uri has an @ in it: if that is from a user name and password, they belong in uid and pwd, after the uri and a "
               "semicolon.";
  }
  return message;
}

namespace {

std::string Explain(const Error& error, const ConnectionTarget& target) {
  const std::string to = target.Origin();
  const bool answered = target.answered || error.answered();
  switch (error.failure()) {
    case Failure::kHostNotFound:
      if (target.host_in_doubt) {
        return "Cannot connect: the host name in the uri was not found. The uri has an @ in it, which it has no use for: a user "
               "name and password belong in uid and pwd, after the uri and a semicolon." + Technical(error, target);
      }
      if (!target.ShowsHost()) return NotAHostName();
      return "Cannot connect to " + to + ": the host name " + OneLine(target.host) + " was not found. Check its spelling, and "
             "that this computer is on the network (or VPN) that knows it." + Technical(error, target);
    case Failure::kHostLookupFailed:
      return "Cannot connect to " + to + ": the host name could not be looked up, because no name server (DNS) answered. Check "
             "this computer's network (or VPN) connection." + Technical(error, target);
    case Failure::kConnectFailed:
      return "Cannot connect to " + to + ": nothing accepted the connection. Check that the server is running, and that the "
             "host and port are right." + Technical(error, target);
    case Failure::kConnectTimedOut:
      return "Timed out connecting to " + to + ". Check the host and port, and that no firewall is in the way (LoginTimeout "
             "sets how many seconds the driver waits).";
    case Failure::kHandshakeTimedOut:
      return "Timed out connecting to " + to + ": something accepted the connection, but did not answer the TLS handshake. "
             "Check that the host and port are the server's, and that it uses TLS there. LoginTimeout sets how many seconds the driver waits.";
    case Failure::kNoAnswer:
      if (answered) {
        return "Timed out waiting for " + to + ": the server is there, but did not finish an answer in time. Try again, or "
               "allow more time with LoginTimeout (in seconds; a sign-in or a new session gets at least 120).";
      }
      if (target.tls) {
        return "Timed out waiting for an answer from " + to + ". Check that the host and port are the server's (LoginTimeout "
               "sets how many seconds the driver waits).";
      }
      return "Timed out waiting for an answer from " + to + ": the server did not answer an unencrypted request. If it uses "
             "TLS, " + EncryptionOn(target) + "; otherwise check that the host and port are the server's. LoginTimeout sets "
             "how many seconds the driver waits.";
    case Failure::kNotTls:
      return "TLS failure with " + to + ": the server answered without TLS. Check the port; if the server is meant to run "
             "without TLS, set " + kUnencrypted + "." + Technical(error, target);
    case Failure::kHandshakeClosed:
      return "TLS failure with " + to + ": the server closed the connection during the TLS handshake. Check the host and "
             "port, and that the server uses TLS there." + Technical(error, target);
    case Failure::kCertificateUntrusted:
    case Failure::kCertificateExpired:
    case Failure::kCertificateNotYetValid:
    case Failure::kCertificateWrongName:
    case Failure::kCertificateRefused:
    case Failure::kCertificateChainIncomplete:
    case Failure::kCertificateNameNotListed:
      return CertificateFailure(error, target);
    case Failure::kClientCertificateRequired:
      return "TLS failure with " + to + ": the server requires a client certificate, and none was sent. Set clientCertificate "
             "and clientKey to the PEM files of a certificate the server accepts and of its private key." + Technical(error, target);
    case Failure::kClientCertificateRefused:
      return "TLS failure with " + to + ": the server refused the client certificate (clientCertificate). It must be current, not "
             "revoked, and signed by a CA the server trusts." + Technical(error, target);
    case Failure::kTlsAnswer:
      return "Connection to " + to + " failed: the server uses TLS, and the connection does not. For TLS, " + EncryptionOn(target) + ".";
    case Failure::kNotHttp:
      return Capital(to) + " answered, but not with HTTP: it is not a Chargewire server. Check the host and port." + Technical(error, target);
    case Failure::kNoHttpAnswer:
      if (answered) return "The connection to " + to + " broke before the end of the server's answer. Try again." + Technical(error, target);
      if (target.tls) {
        return "Connection to " + to + " failed: the server did not answer as a Chargewire server does. Check the host and "
               "port." + Technical(error, target);
      }
      return "Connection to " + to + " failed: the server did not answer an unencrypted request. If it uses TLS, " +
             EncryptionOn(target) + "; otherwise check the host and port." + Technical(error, target);
    case Failure::kNotChargewire:
      return AnotherServer(error, target);
    default:
      break;
  }
  // The server's own answer. It can't tell a missing password from a wrong one; the driver can.
  if (error.status() == 401 && (target.auth_type == "basic" || target.auth_type == "password") && !target.gave_token &&
      (!target.gave_user || !target.gave_password)) {
    const char* missing = target.gave_user ? "no password was given (set pwd)"
                          : target.gave_password ? "no user name was given (set uid)"
                                                 : "no user name or password was given (set uid and pwd)";
    const auto answer = Clean(error.detail(), target);
    return "Sign-in to " + to + " failed: " + missing + "." + (answer.empty() ? "" : " The server's answer: " + answer);
  }
  return WithServer(error, target);
}

}  // namespace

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
    // What exists is a path, whatever its name.
    std::error_code ec;
    std::filesystem::file_status status;
    std::filesystem::path place;
    try {
      place = PathOf(path);
      status = std::filesystem::status(place, ec);
    } catch (const std::exception&) {
      status.type(std::filesystem::file_type::not_found);
    }
    if (!std::filesystem::exists(status)) {
      if (IsPemText(path)) return start + option + " must be the path of a PEM file, not the text of one.";
      if (ShowsPath(path)) return start + "the " + option + " file " + OneLine(path) + " does not exist.";
      return start + option + " is not the path of a file that exists. It must be the path of a PEM file, not the text of one.";
    }
    const std::string named = start + "the " + option + " file " + OneLine(path) + " ";
    if (std::filesystem::is_directory(status)) return named + "is a folder; it must be a PEM file.";
    std::ifstream file(place, std::ios::binary);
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
  size_t distance = (plain.size() < 6 ? 1 : plain.size() < 12 ? 2 : 3) + 1;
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
  // Close to a known one, it is a misspelling and can be named. Anything else may be the rest of a
  // password with a ';' in it.
  if (const auto meant = Suggestion(name); !meant.empty()) {
    return "The connection option " + OneLine(name) + " is not known and was ignored. Did you mean " + meant + "?";
  }
  return "An unknown connection option was ignored. Check the spelling of the options, and put a value that contains ; or other "
         "special characters in braces, as in pwd={value}, with } written as }}.";
}

}  // namespace driver::chargewire_odbc
