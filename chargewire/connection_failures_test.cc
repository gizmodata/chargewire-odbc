// Copyright (C) 2026 GizmoData LLC. Apache-2.0.
// Connections that fail: one test for each way, against listeners here in the test process.
// Every message names the server and the option to change, in this driver's own words, and none
// repeats a credential; a server that never answers is given up after the login timeout, which
// cuts short neither a long statement, nor a server that resumes, nor a browser sign-in.

#include "chargewire_connection.h"

#include <odbcabstraction/exceptions.h>
#include <odbcabstraction/platform.h>
#include <odbcabstraction/spi/statement.h>
#include <sql.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "gtest/gtest.h"
#include "test_stub_server.h"
#include "../third_party/chargewire/cpp/tests/scripted_listener.hpp"

namespace driver::chargewire_odbc {
namespace {

using namespace std::chrono_literals;
using namespace test_stub;
using chargewire_test_stub::ClosedPort;
using chargewire_test_stub::HttpAnswer;
using chargewire_test_stub::MakeCertificate;
using chargewire_test_stub::ScriptedListener;
using chargewire_test_stub::TestFolder;
using odbcabstraction::Connection;
using std::chrono::steady_clock;
using Properties = Connection::ConnPropertyMap;

// How many times slower than a laptop this machine may be, for the upper bounds only.
int Patience() {
  const char* scale = std::getenv("CHARGEWIRE_TEST_TIMEOUT_SCALE");
  return std::max(5, scale != nullptr ? std::atoi(scale) : 0);
}

Properties To(uint16_t port, bool tls, const Properties& extra = {}) {
  Properties properties = {{"host", "127.0.0.1"}, {"port", std::to_string(port)}, {"useEncryption", tls ? "true" : "false"},
                           {"uid", "joe"}, {"pwd", "s3cret-pw"}, {"LoginTimeout", "20"}};
  for (const auto& [key, value] : extra) properties[key] = value;
  return properties;
}

struct Failed {
  std::string state;
  std::string message;
  bool Has(const std::string& text) const { return message.find(text) != std::string::npos; }
};
std::ostream& operator<<(std::ostream& out, const Failed& f) { return out << f.state << ": " << f.message; }

Failed ConnectError(const Properties& properties) {
  ChargewireConnection connection(odbcabstraction::V_3);
  std::vector<std::string> missing;
  try {
    connection.Connect(properties, missing);
  } catch (const odbcabstraction::DriverException& e) {
    Failed failed{e.GetSqlState(), e.GetMessageText()};
    EXPECT_FALSE(failed.Has("s3cret")) << failed;
    EXPECT_FALSE(std::any_of(failed.message.begin(), failed.message.end(), [](unsigned char c) { return c < 0x20; })) << failed;
    return failed;
  }
  ADD_FAILURE() << "connected";
  return {};
}

std::string Http(uint16_t port) { return "http://127.0.0.1:" + std::to_string(port); }
std::string Https(uint16_t port) { return "https://127.0.0.1:" + std::to_string(port); }

TEST(ConnectionFailures, NothingListens) {
  const auto port = ClosedPort();
  const auto failed = ConnectError(To(port, false));
  EXPECT_EQ(failed.state, "08S01");
  EXPECT_EQ(failed.message.find("Cannot connect to " + Http(port) + ": nothing accepted the connection. Check that the server "
                                "is running, and that the host and port are right. ["), 0u) << failed;
}

TEST(ConnectionFailures, UnknownHost) {
  const auto failed = ConnectError(To(31337, true, {{"host", "no-such-host.invalid"}}));
  EXPECT_EQ(failed.state, "08S01");
  EXPECT_TRUE(failed.Has("https://no-such-host.invalid:31337: the host name no-such-host.invalid was not found")) << failed;
}

TEST(ConnectionFailures, AServerThatNeverAnswersIsGivenUpAfterTheLoginTimeout) {
  for (const bool tls : {false, true}) {
    ScriptedListener silent(std::nullopt);
    const auto started = steady_clock::now();
    const auto failed = ConnectError(To(silent.port(), tls, {{"LoginTimeout", "1"}}));
    const auto took = steady_clock::now() - started;
    EXPECT_GE(took, 950ms);
    EXPECT_LT(took, 1900ms * Patience());
    EXPECT_EQ(silent.connections(), 1) << "tried twice, which takes twice as long";
    EXPECT_EQ(failed.state, "08S01");
    EXPECT_TRUE(failed.Has("Timed out")) << failed;
    EXPECT_TRUE(failed.Has(tls ? Https(silent.port()) : Http(silent.port()))) << failed;
    EXPECT_TRUE(failed.Has(tls ? "set useEncryption=false (the password is then sent unencrypted)" : "set useEncryption=true")) << failed;
    EXPECT_TRUE(failed.Has("LoginTimeout")) << failed;
  }
}

TEST(ConnectionFailures, TheLoginTimeoutAttributeCoversItToo) {
  ScriptedListener silent(std::nullopt);
  auto properties = To(silent.port(), false);
  properties.erase("LoginTimeout");
  ChargewireConnection connection(odbcabstraction::V_3);
  // Unset: 30 seconds, and SQLGetConnectAttr says so.
  EXPECT_EQ(boost::get<uint32_t>(*connection.GetAttribute(Connection::LOGIN_TIMEOUT)), 30u);
  connection.SetAttribute(Connection::LOGIN_TIMEOUT, static_cast<uint32_t>(1));
  std::vector<std::string> missing;
  const auto started = steady_clock::now();
  EXPECT_THROW(connection.Connect(properties, missing), odbcabstraction::DriverException);
  EXPECT_GE(steady_clock::now() - started, 950ms);
  EXPECT_LT(steady_clock::now() - started, 1900ms * Patience());
}

TEST(ConnectionFailures, ALoginTimeoutOfZeroWaits) {
  // The first answer comes after longer than a login timeout of 1 s would wait.
  for (const bool attribute : {false, true}) {
    StubServer slow([](const std::string& method, const std::string& path, int) {
      if (method == "GET") std::this_thread::sleep_for(1500ms);
      return Serving(method, path);
    });
    ChargewireConnection connection(odbcabstraction::V_3);
    // The property wins over the attribute, which some programs set on every connection.
    connection.SetAttribute(Connection::LOGIN_TIMEOUT, static_cast<uint32_t>(attribute ? 0 : 1));
    std::vector<std::string> missing;
    EXPECT_NO_THROW(connection.Connect(slow.Properties(attribute ? std::map<std::string, std::string>{}
                                                                 : std::map<std::string, std::string>{{"LoginTimeout", "0"}}), missing));
    connection.Close();
  }
}

TEST(ConnectionFailures, LoginTimeoutIsWholeSeconds) {
  for (const auto* bad : {"-1", "x", "1.5", "", "86401", "99999999999999999999"}) {
    const auto failed = ConnectError({{"LoginTimeout", bad}});
    EXPECT_EQ(failed.state, "HY024") << bad;
    EXPECT_TRUE(failed.Has("LoginTimeout must be a whole number of seconds")) << failed;
  }
}

TEST(ConnectionFailures, TheLoginTimeoutDoesNotCutAResumingServerShort) {
  StubServer stub([](const std::string& method, const std::string& path, int nth) {
    if (method == "POST" && nth < 1) return Resuming("1");
    if (method == "POST" && path == kToken) std::this_thread::sleep_for(1500ms);  // and holds the sign-in
    return Serving(method, path);
  });
  ChargewireConnection connection(odbcabstraction::V_3);
  std::vector<std::string> missing;
  const auto started = steady_clock::now();
  EXPECT_NO_THROW(connection.Connect(stub.Properties({{"LoginTimeout", "1"}}), missing));
  EXPECT_GE(steady_clock::now() - started, 3500ms);
  connection.Close();
}

TEST(ConnectionFailures, TheLoginTimeoutDoesNotCutAStatementShort) {
  const std::string prepared = std::string(kSessions) + "/s1/prepared";
  StubServer stub([&](const std::string& method, const std::string& path, int) -> Answer {
    if (method == "POST" && path == prepared) {
      std::this_thread::sleep_for(2500ms);
      return {201, "application/json", R"({"prepared_id":"p0","result_kind":"update"})", {}};
    }
    return Serving(method, path);
  });
  ChargewireConnection connection(odbcabstraction::V_3);
  std::vector<std::string> missing;
  connection.Connect(stub.Properties({{"LoginTimeout", "1"}}), missing);
  auto statement = connection.CreateStatement();
  EXPECT_NO_THROW(statement->Prepare("SELECT 1"));
  statement.reset();
  connection.Close();
}

TEST(ConnectionFailures, TheLoginTimeoutDoesNotCutABrowserSignInShort) {
  StubServer stub([](const std::string& method, const std::string& path, int nth) -> Answer {
    if (path == "/chargewire/v1/auth/oauth/flows") {
      return {201, "application/json", R"({"flow_id":"f1","poll_secret":"p","authorize_url":"https://idp.example/x","poll_interval_s":1})", {}};
    }
    if (path.find("/oauth/flows/f1") != std::string::npos) {
      if (nth < 2) return {200, "application/json", R"({"state":"pending"})", {}};
      return {200, "application/json", R"({"state":"complete","access_token":"t","expires_in":3600})", {}};
    }
    return Serving(method, path);
  });
  ChargewireConnection connection(odbcabstraction::V_3);
  std::vector<std::string> missing;
  const auto started = steady_clock::now();
  EXPECT_NO_THROW(connection.Connect(stub.Properties({{"LoginTimeout", "1"}, {"authType", "external"}, {"oauthBrowser", "none"}}), missing));
  EXPECT_GE(steady_clock::now() - started, 1900ms);
  connection.Close();
}

TEST(ConnectionFailures, TlsToAServerWithoutIt) {
  ScriptedListener plain(HttpAnswer("400 Bad Request", ""));
  const auto failed = ConnectError(To(plain.port(), true));
  EXPECT_EQ(failed.state, "08S01");
  EXPECT_TRUE(failed.Has("TLS failure with " + Https(plain.port()) + ": the server answered without TLS")) << failed;
  EXPECT_TRUE(failed.Has("set useEncryption=false (the password is then sent unencrypted)")) << failed;

  ScriptedListener closes("");
  const auto closed = ConnectError(To(closes.port(), true));
  EXPECT_TRUE(closed.Has("closed the connection during the TLS handshake")) << closed;
}

TEST(ConnectionFailures, NoTlsToAServerWithIt) {
  // What TLS servers do with plain HTTP: a TLS alert, nothing at all, or an HTTP 400.
  for (const auto& answer : {std::string("\x15\x03\x01\x00\x02\x02\x46\r\n\r\n", 11), std::string(),
                             HttpAnswer("400 Bad Request", "<html>The plain HTTP request was sent to HTTPS port</html>")}) {
    ScriptedListener server(answer);
    const auto failed = ConnectError(To(server.port(), false));
    EXPECT_TRUE(failed.Has(Http(server.port()))) << failed;
    EXPECT_TRUE(failed.Has("uses TLS, set useEncryption=true")) << failed;
    EXPECT_FALSE(failed.Has("<html>")) << failed;
  }
  ScriptedListener closes("");
  const auto from_uri = ConnectError(
      {{"uri", "chargewire://127.0.0.1:" + std::to_string(closes.port()) + "?tls=false"}, {"uid", "joe"}, {"pwd", "s3cret-pw"}});
  EXPECT_TRUE(from_uri.Has("set useEncryption=true (it overrides the uri)")) << from_uri;
}

TEST(ConnectionFailures, AnotherWebServer) {
  for (const std::string status : {"200 OK", "404 Not Found"}) {
    ScriptedListener web(HttpAnswer(status, "<html><body>nginx</body></html>"));
    const auto failed = ConnectError(To(web.port(), false));
    EXPECT_EQ(failed.state, "HY000");
    EXPECT_EQ(failed.message, Http(web.port()) + " answered, but not as a Chargewire server does (HTTP " + status.substr(0, 3) +
                                  "). Check the host and port.");
  }
  ScriptedListener web(HttpAnswer("404 Not Found", ""));
  const auto path = ConnectError(To(web.port(), false, {{"basePath", "/custom"}}));
  EXPECT_TRUE(path.Has("basePath (/custom)")) << path;
  ScriptedListener proxy(HttpAnswer("502 Bad Gateway", "<html></html>"));
  const auto down = ConnectError(To(proxy.port(), false));
  EXPECT_TRUE(down.Has("proxy or load balancer whose server is down")) << down;
}

TEST(ConnectionFailures, CertificatesThatDoNotVerifyAreToldApart) {
  const TestFolder folder;
  const auto ca = MakeCertificate("DNS:ca", -10, 10, nullptr, true);
  const std::string roots = folder.Write("ca.pem", ca.certificate);
  struct Case {
    chargewire_test_stub::TestCertificate server;
    std::string roots;
    std::string says;
  };
  const Case cases[] = {
      {MakeCertificate("IP:127.0.0.1", -1, 1), "", "is not trusted. If the server uses a private CA or a self-signed certificate, set trustedCerts to"},
      {MakeCertificate("IP:127.0.0.1", -1, 1), roots, "is not trusted: trustedCerts (" + roots + ") does not have the CA certificate that signed it"},
      {MakeCertificate("IP:127.0.0.1", -3, -2, &ca), roots, "has expired. Renew it on the server."},
      {MakeCertificate("IP:127.0.0.1", 2, 3, &ca), roots, "is not valid yet. Check the clocks"},
      {MakeCertificate("DNS:db.example.com", -1, 1, &ca), roots, "is not for 127.0.0.1. Set host to a name the certificate is for."},
  };
  for (const auto& c : cases) {
    ScriptedListener server(HttpAnswer("200 OK", ""), c.server);
    const auto failed = ConnectError(To(server.port(), true, {{"trustedCerts", c.roots}}));
    EXPECT_EQ(failed.state, "08S01") << failed;
    EXPECT_TRUE(failed.Has("TLS failure with " + Https(server.port()) + ": the server's certificate")) << failed;
    EXPECT_TRUE(failed.Has(c.says)) << failed;
    EXPECT_FALSE(failed.Has("disableCertificateVerification")) << failed;
  }
}

TEST(ConnectionFailures, CertificateFilesThatCannotBeUsed) {
  const TestFolder folder;
  const auto certificate = MakeCertificate("DNS:x", -1, 1);
  const std::string good = folder.Write("cert.pem", certificate.certificate);
  const std::string text = folder.Write("notes.txt", "hello");
  const auto check = [&](const Properties& extra, const std::string& says) {
    const auto failed = ConnectError(To(31337, true, extra));
    EXPECT_EQ(failed.state, "HY000") << failed;
    EXPECT_TRUE(failed.Has("Cannot set up TLS for " + Https(31337) + ": ")) << failed;
    EXPECT_TRUE(failed.Has(says)) << failed;
    EXPECT_FALSE(failed.Has("BEGIN")) << failed;
  };
  check({{"trustedCerts", folder.path() + "/none.pem"}}, "the trustedCerts file " + folder.path() + "/none.pem does not exist.");
  check({{"trustedCerts", folder.path()}}, "is a folder; it must be a PEM file.");
  check({{"trustedCerts", text}}, "the trustedCerts file " + text + " is not a PEM file with certificates.");
  check({{"trustedCerts", certificate.certificate}}, "trustedCerts must be the path of a PEM file, not the text of one.");
  check({{"clientCertificate", good}}, "clientCertificate is set but clientKey is not.");
  check({{"clientKey", good}}, "clientKey is set but clientCertificate is not.");
  check({{"clientCertificate", good}, {"clientKey", certificate.key}}, "clientKey must be the path of a PEM file");
  check({{"clientCertificate", good}, {"clientKey", good}}, "the clientKey file " + good + " is not a PEM file with a private key.");
}

TEST(ConnectionFailures, AMissingPasswordIsSaidToBeMissing) {
  StubServer refuses([](const std::string& method, const std::string& path, int) -> Answer {
    if (path != kToken) return Serving(method, path);
    return {401, "application/problem+json", R"({"status":401,"code":"invalid_credentials","detail":"sign-in failed"})", {}};
  });
  const auto wrong = ConnectError(refuses.Properties());
  EXPECT_EQ(wrong.state, "28000");
  EXPECT_EQ(wrong.message.find("sign-in failed (server http://127.0.0.1:"), 0u) << wrong;
  auto properties = refuses.Properties();
  properties.erase("pwd");
  const auto no_password = ConnectError(properties);
  EXPECT_EQ(no_password.state, "28000");
  EXPECT_TRUE(no_password.Has("no password was given (set pwd)")) << no_password;
  properties.erase("uid");
  EXPECT_TRUE(ConnectError(properties).Has("no user name or password was given (set uid and pwd)"));
}

TEST(ConnectionFailures, AnEmptyPasswordAServerAcceptsStillConnects) {
  StubServer stub([](const std::string& method, const std::string& path, int) { return Serving(method, path); });
  auto properties = stub.Properties();
  properties.erase("pwd");
  ChargewireConnection connection(odbcabstraction::V_3);
  std::vector<std::string> missing;
  EXPECT_NO_THROW(connection.Connect(properties, missing));
  EXPECT_FALSE(connection.GetDiagnostics().HasWarning());
  connection.Close();
}

TEST(ConnectionFailures, AStoppedServersFirstStatementExplainsToo) {
  // Connected lazily: the sign-in, and its failure, come with the first statement.
  StubServer stopped([](const std::string& method, const std::string& path, int) -> Answer {
    if (method == "GET") {
      return {200, "application/json", R"({"protocol":"chargewire","protocol_versions":["1"],"server":{"name":"stub","version":"0"},)"
              R"("capabilities":[],"auth":{"grant_types":["password"]},"state":"stopped"})", {}};
    }
    return {502, "text/html", "<html>bad gateway</html>", {}};
  });
  ChargewireConnection connection(odbcabstraction::V_3);
  std::vector<std::string> missing;
  connection.Connect(stopped.Properties(), missing);
  auto statement = connection.CreateStatement();
  try {
    statement->Prepare("SELECT 1");
    FAIL() << "prepared";
  } catch (const odbcabstraction::DriverException& e) {
    EXPECT_NE(e.GetMessageText().find("proxy or load balancer whose server is down"), std::string::npos) << e.GetMessageText();
    EXPECT_EQ(e.GetMessageText().find("<html>"), std::string::npos) << e.GetMessageText();
  }
  statement.reset();
  connection.Close();
}

// ---- Unknown options ----

std::vector<std::pair<std::string, std::string>> Warnings(const std::map<std::string, std::string>& extra) {
  StubServer stub([](const std::string& method, const std::string& path, int) { return Serving(method, path); });
  ChargewireConnection connection(odbcabstraction::V_3);
  std::vector<std::string> missing;
  connection.Connect(stub.Properties(extra), missing);
  std::vector<std::pair<std::string, std::string>> warnings;
  for (uint32_t i = 0; connection.GetDiagnostics().HasRecord(i); i++) {
    warnings.emplace_back(connection.GetDiagnostics().GetSQLState(i), connection.GetDiagnostics().GetMessageText(i));
  }
  connection.Close();
  return warnings;
}

TEST(UnknownOptions, AreWarnedAboutWithTheNearestKnownOne) {
  for (const auto& [name, meant] : std::map<std::string, std::string>{
           {"trustedCert", "trustedCerts"}, {"useEncription", "useEncryption"}, {"Database", "defaultCatalog"},
           {"Server", "host"}, {"connect_timeout", "LoginTimeout"}, {"tlsRootCerts", "trustedCerts"}, {"passwrd", "password"}}) {
    const auto warnings = Warnings({{name, "s3cret-value"}});
    ASSERT_EQ(warnings.size(), 1u) << name;
    EXPECT_EQ(warnings[0].first, "01S00");
    EXPECT_NE(warnings[0].second.find("The connection option " + name + " is not known and was ignored. Did you mean " + meant + "?"),
              std::string::npos) << warnings[0].second;
    EXPECT_EQ(warnings[0].second.find("s3cret"), std::string::npos) << warnings[0].second;
  }
  const auto unlike = Warnings({{"zzzzqqqq", "1"}});
  ASSERT_EQ(unlike.size(), 1u);
  EXPECT_EQ(unlike[0].second.find("Did you mean"), std::string::npos) << unlike[0].second;
}

TEST(UnknownOptions, TheRestOfAnUnbracedPasswordIsNotShown) {
  const auto warnings = Warnings({{"s3cret$rest", ""}});
  ASSERT_EQ(warnings.size(), 1u);
  EXPECT_EQ(warnings[0].second.find("s3cret"), std::string::npos) << warnings[0].second;
  EXPECT_NE(warnings[0].second.find("must be in braces"), std::string::npos) << warnings[0].second;
}

TEST(UnknownOptions, WhatDriverManagersAndToolsAddIsNotWarnedAbout) {
  std::map<std::string, std::string> added;
  for (const auto* name : {"DSN", "DRIVER", "FILEDSN", "SAVEFILE", "Description", "Setup", "Trace", "TraceFile", "Threading", "FileUsage",
                           "UsageCount", "APP", "WSID", "Trusted_Connection", "LANGUAGE", "Persist Security Info", "Extended Properties",
                           "Provider", "Mode", "Initial File Name"}) {
    added[name] = "x";
  }
  EXPECT_TRUE(Warnings(added).empty());
  // And every option this driver documents.
  EXPECT_TRUE(Warnings({{"ReadOnly", "false"}, {"authType", "basic"}, {"disableCertificateVerification", "false"}, {"trustedCerts", ""},
                        {"useSystemTrustStore", "true"}, {"clientCertificate", ""}, {"clientKey", ""}, {"basePath", "/chargewire"},
                        {"defaultCatalog", ""}, {"defaultSchema", ""}, {"queryTag", ""}, {"oauthTimeoutSeconds", "300"}, {"oauthBrowser", ""},
                        {"ResumeTimeout", "600"}, {"LoginTimeout", "30"}, {"StringColumnLength", "1024"}, {"UseWideChar", "true"},
                        {"HideSQLTablesListing", "false"}, {"ChunkBufferCapacity", "5"}, {"UseExtendedFlightSQLBuffer", "false"}}).empty());
}

TEST(UnknownOptions, AreNamedWhenTheConnectionFailsToo) {
  ChargewireConnection connection(odbcabstraction::V_3);
  std::vector<std::string> missing;
  EXPECT_THROW(connection.Connect(To(ClosedPort(), true, {{"trustedCert", "x"}}), missing), odbcabstraction::DriverException);
  ASSERT_TRUE(connection.GetDiagnostics().HasWarning());
  EXPECT_EQ(connection.GetDiagnostics().GetSQLState(0), "01S00");
}

// ---- The URI's parameters ----

std::string UriError(const std::string& uri) {
  try {
    ChargewireConnection::BuildConnectOptions({{"uri", uri}});
  } catch (const odbcabstraction::DriverException& e) {
    EXPECT_EQ(e.GetSqlState(), "08001");
    return e.GetMessageText();
  }
  ADD_FAILURE() << "accepted " << uri;
  return "";
}

TEST(UriParameters, AMisspelledOneIsNamedWithTheOneThereIs) {
  const auto message = UriError("chargewire://h?tsl=false");
  EXPECT_NE(message.find("the parameter tsl is not known. The only one is tls (tls=false for a server without TLS)"), std::string::npos) << message;
}
TEST(UriParameters, AConnectionOptionIsSentToItsPlace) {
  const auto message = UriError("chargewire://h?trustedCerts=/s3cret/ca.pem");
  EXPECT_NE(message.find("trustedCerts is a connection option, not part of the URI: put it after the URI and a semicolon"), std::string::npos) << message;
  EXPECT_EQ(message.find("s3cret"), std::string::npos) << message;
}
TEST(UriParameters, HttpAndHttpsTakeNone) {
  const auto message = UriError("https://h?tls=false");
  EXPECT_NE(message.find("the parameter tls is not known. https:// takes none"), std::string::npos) << message;
}
TEST(UriParameters, ACredentialIsNotShown) {
  for (const auto* uri : {"chargewire://h?s3cret", "chargewire://joe:pw?s3cret=1@h", "chargewire://h?a%24s3cret=1"}) {
    EXPECT_EQ(UriError(uri).find("s3cret"), std::string::npos) << uri;
  }
}

}  // namespace
}  // namespace driver::chargewire_odbc
