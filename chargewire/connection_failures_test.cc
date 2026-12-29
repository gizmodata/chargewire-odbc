// Copyright (C) 2026 GizmoData LLC. Apache-2.0.
// Connections that fail: one test for each way, against listeners here in the test process.
// Every message names the server and the option to change, in this driver's own words, and none
// repeats a credential; a server that never answers is given up after the login timeout, which
// cuts short neither a long statement, nor a server that resumes, nor a browser sign-in.

#include "chargewire_connection.h"

#include <odbcabstraction/exceptions.h>
#include <odbcabstraction/platform.h>
#include <odbcabstraction/spi/statement.h>
#include <openssl/crypto.h>
#include <openssl/opensslv.h>
#include <sql.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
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

// For one test, the least time a sign-in or a new session is given.
class ShortSignInWait {
 public:
  explicit ShortSignInWait(std::chrono::milliseconds wait) : before_(ChargewireConnection::min_sign_in_wait) {
    ChargewireConnection::min_sign_in_wait = wait;
  }
  ~ShortSignInWait() { ChargewireConnection::min_sign_in_wait = before_; }

 private:
  std::chrono::milliseconds before_;
};

std::string Http(uint16_t port) { return "http://127.0.0.1:" + std::to_string(port); }
std::string Https(uint16_t port) { return "https://127.0.0.1:" + std::to_string(port); }

// Built with one OpenSSL's headers and linked with another's library, TLS may misbehave in any way.
TEST(Build, OpenSslsHeadersAreThoseOfTheLibraryLinked) {
  EXPECT_EQ(OPENSSL_VERSION_MAJOR, OPENSSL_version_major()) << OPENSSL_VERSION_TEXT << " / " << OpenSSL_version(OPENSSL_VERSION);
  EXPECT_EQ(OPENSSL_VERSION_MINOR, OPENSSL_version_minor()) << OPENSSL_VERSION_TEXT << " / " << OpenSSL_version(OPENSSL_VERSION);
}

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
    EXPECT_TRUE(failed.Has(tls ? "and that it uses TLS there" : "did not answer an unencrypted request. If it uses TLS, set useEncryption=true")) << failed;
    EXPECT_FALSE(failed.Has("useEncryption=false")) << failed;  // nothing says TLS is what is wrong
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
  EXPECT_FALSE(ConnectError({{"LoginTimeout", "s3cret"}}).Has("s3cret"));
  EXPECT_FALSE(ConnectError({{"ResumeTimeout", "s3cret"}}).Has("s3cret"));
  EXPECT_FALSE(ConnectError({{"authType", "s3cret"}}).Has("s3cret"));
  for (const auto* port : {"s3cret", "0", "65536", "80x", ""}) {
    const auto failed = ConnectError({{"port", port}});
    EXPECT_EQ(failed.state, "HY024");
    EXPECT_EQ(failed.message, "Invalid port: it must be a number from 1 to 65535");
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
  // The statement takes longer than every limit there is while connecting.
  const ShortSignInWait wait(1s);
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
  EXPECT_FALSE(closed.Has("useEncryption=false")) << closed;
}

TEST(ConnectionFailures, NoTlsToAServerWithIt) {
  // What TLS servers do with plain HTTP: a TLS alert, nothing at all, or an HTTP 400.
  for (const auto& answer : {std::string("\x15\x03\x01\x00\x02\x02\x46\r\n\r\n", 11), std::string(),
                             HttpAnswer("400 Bad Request", "<html>The plain HTTP request was sent to HTTPS port</html>")}) {
    ScriptedListener server(answer);
    const auto failed = ConnectError(To(server.port(), false));
    EXPECT_TRUE(failed.Has(Http(server.port()))) << failed;
    EXPECT_TRUE(failed.Has("TLS, set useEncryption=true")) << failed;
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
  const auto middle = MakeCertificate("DNS:middle", -10, 10, &ca, true, "Middle CA");
  const std::string roots = folder.Write("ca.pem", ca.certificate);
  struct Case {
    chargewire_test_stub::TestCertificate server;
    std::string roots;
    std::string says;
  };
  const Case cases[] = {
      {MakeCertificate("IP:127.0.0.1", -1, 1), "", "is not trusted. If the server uses a private CA or a self-signed certificate, set trustedCerts to"},
      {MakeCertificate("IP:127.0.0.1", -1, 1), roots, "is not trusted: trustedCerts (" + roots + ") does not have the CA certificate that signed it. If you trust this server, set "
       "trustedCerts to a PEM file with the CA certificate that signed it and every CA certificate above that one, up to the root"},
      {MakeCertificate("IP:127.0.0.1", -3, -2, &ca), roots, "has expired. Renew it on the server."},
      {MakeCertificate("IP:127.0.0.1", 2, 3, &ca), roots, "is not valid yet. Check the clocks"},
      {MakeCertificate("DNS:db.example.com", -1, 1, &ca), roots, "is not for 127.0.0.1. Set host to a name the certificate is for, or have the certificate issued again with this one among "
       "its subject alternative names. [it is for db.example.com]"},
      {MakeCertificate("", -1, 1, &ca, false, "127.0.0.1"), roots,
       "names 127.0.0.1 only as its Common Name, which does not count for an IP address. Have it issued again with this address"},
      {MakeCertificate("IP:127.0.0.1", -1, 1, &middle), folder.Write("middle.pem", middle.certificate),
       "has a certificate of its chain, but not the CA certificate that signed that one. Add the missing CA certificates to the file"},
  };
  for (const auto& c : cases) {
    ScriptedListener server(HttpAnswer("200 OK", ""), c.server);
    const auto failed = ConnectError(To(server.port(), true, {{"trustedCerts", c.roots}}));
    EXPECT_EQ(failed.state, "08S01") << failed;
    EXPECT_TRUE(failed.Has("TLS failure with " + Https(server.port()) + ": the server's certificate")) << failed;
    EXPECT_TRUE(failed.Has(c.says)) << failed;
    EXPECT_FALSE(failed.Has("disableCertificateVerification")) << failed;
  }
  // Following the advice for a chain that is not whole works: the server is reached.
  ScriptedListener server(HttpAnswer("200 OK", ""), MakeCertificate("IP:127.0.0.1", -1, 1, &middle));
  const auto whole = folder.Write("whole.pem", middle.certificate + ca.certificate);
  EXPECT_TRUE(ConnectError(To(server.port(), true, {{"trustedCerts", whole}})).Has("answered, but not as a Chargewire server"));
}

TEST(ConnectionFailures, AClientCertificateIsAskedFor) {
  const TestFolder folder;
  const auto ca = MakeCertificate("DNS:ca", -10, 10, nullptr, true);
  const auto alien = MakeCertificate("DNS:alien", -10, 10, nullptr, true, "Another CA");
  const auto server = MakeCertificate("IP:127.0.0.1", -1, 1, &ca);
  const auto wrong = MakeCertificate("DNS:joe", -1, 1, &alien);
  for (const bool tls12 : {false, true}) {
    ScriptedListener listener(HttpAnswer("200 OK", ""), server, chargewire_test_stub::ClientCheck{ca.certificate, tls12});
    const Properties roots = {{"trustedCerts", folder.Write("ca.pem", ca.certificate)}};
    const auto none = ConnectError(To(listener.port(), true, roots));
    EXPECT_EQ(none.state, "08S01") << none;
    EXPECT_TRUE(none.Has("TLS failure with " + Https(listener.port()) + ": the server requires a client certificate, and none was sent. "
                         "Set clientCertificate and clientKey")) << none;
    auto with = roots;
    with["clientCertificate"] = folder.Write("wrong.pem", wrong.certificate);
    with["clientKey"] = folder.Write("wrong.key", wrong.key);
    const auto refused = ConnectError(To(listener.port(), true, with));
    EXPECT_TRUE(refused.Has("the server refused the client certificate (clientCertificate)")) << refused;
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
  // The name of a file is UTF-8, on Windows too.
  const std::string named = folder.Write("zertifikat-\xC3\xBC\xE8\xA8\xBC.pem", "hello");
  check({{"trustedCerts", named}}, "the trustedCerts file " + named + " is not a PEM file with certificates.");
}

TEST(ConnectionFailures, AFileNamedInUtf8Works) {
  const TestFolder folder;
  const auto ca = MakeCertificate("DNS:ca", -10, 10, nullptr, true);
  // Whatever its name: this one looks like the text of a PEM file, too.
  for (const std::string name : {"zertifikat-\xC3\xBC\xE8\xA8\xBC.pem", "-----MIIEvQIBADANBg", "with space.crt"}) {
    ScriptedListener server(HttpAnswer("200 OK", ""), MakeCertificate("IP:127.0.0.1", -1, 1, &ca));
    const auto failed = ConnectError(To(server.port(), true, {{"trustedCerts", folder.Write(name, ca.certificate)}}));
    EXPECT_TRUE(failed.Has("answered, but not as a Chargewire server does")) << failed;
  }
}

TEST(ConnectionFailures, KeyTextGivenAsAPathIsNotRepeated) {
  const TestFolder folder;
  const auto certificate = MakeCertificate("DNS:x", -1, 1);
  const std::string good = folder.Write("cert.pem", certificate.certificate);
  // The key's text as people paste it: whole, without its header, on one line, a part of it.
  std::string body = certificate.key.substr(certificate.key.find('\n') + 1);
  body = body.substr(0, body.find("-----"));
  std::string line = body;
  std::erase(line, '\n');
  for (const auto& text : {certificate.key, body, line, line.substr(0, 40), "/" + line, "/ab/" + line, line.substr(20) + "==",
                           "-----BEGIN PRIVATE KEY-----" + line, std::string("MIIEvQIBADANBgkqhkiG9w0"),
                           std::string("https://joe:s3cret@h/ca.pem")}) {
    for (const auto& extra : {Properties{{"trustedCerts", text}}, Properties{{"clientCertificate", good}, {"clientKey", text}},
                              Properties{{"clientCertificate", text}, {"clientKey", good}}}) {
      const auto failed = ConnectError(To(31337, true, extra));
      EXPECT_EQ(failed.state, "HY000") << failed;
      EXPECT_TRUE(failed.Has("the path of a PEM file, not the text of one")) << failed;
      EXPECT_FALSE(failed.Has(line.substr(24, 12))) << failed;
      EXPECT_FALSE(failed.Has("MIIE")) << failed;
      EXPECT_FALSE(failed.Has(line.substr(0, 20))) << failed;
    }
  }
}

TEST(ConnectionFailures, AHostThatIsNotOneIsNotRepeated) {
  for (const auto* host : {"joe:s3cret@127.0.0.1", "https://joe:s3cret@db.example.invalid", "joe:s3cret", "db.invalid/s3cret",
                           "db.invalid?password=s3cret", "s3cret@db.invalid", "db.invalid#s3cret", "db.invalid s3cret"}) {
    const auto failed = ConnectError(To(31337, false, {{"host", host}}));
    EXPECT_EQ(failed.state, "08S01") << failed;
    EXPECT_TRUE(failed.Has("host is not a host name. It takes only the name or address of the server")) << failed;
    EXPECT_FALSE(failed.Has("invalid")) << failed;
  }
  // Also in the messages before anything is connected.
  EXPECT_FALSE(ConnectError(To(31337, true, {{"host", "joe:s3cret@h"}, {"trustedCerts", "/no/such.pem"}})).Has("s3cret"));
  // An address is one, with its colons.
  EXPECT_TRUE(ConnectError(To(ClosedPort(), false, {{"host", "::1"}})).Has("http://[::1]:"));
}

TEST(ConnectionFailures, AUriWithACredentialInItIsNotRepeated) {
  for (const auto* uri : {"chargewire://s3cret/more@db.invalid", "chargewire://joe:s3cret/x@db.invalid", "chargewire://joe:s3cret#x@db.invalid",
                          "chargewire://joe:s3cret?x@db.invalid", "chargewire://joe:s3cret@db.invalid", "joe:s3cret@db.invalid",
                          "chargewire://joe:s3cret:x@db.invalid", "chargewire://s3cret%40db.invalid", "//joe:s3cret@db.invalid",
                          "chargewire://db.invalid?password=s3cret", "chargewire://db.invalid?token=s3cret&tls=false",
                          "chargewire://db.invalid?s3cret=1", "chargewire://db.invalid?tls=s3cret", "chargewire://db.invalid:s3cret"}) {
    const auto failed = ConnectError({{"uri", uri}, {"uid", "joe"}, {"pwd", "s3cret-pw"}, {"LoginTimeout", "20"}});  // checks for s3cret
    EXPECT_FALSE(failed.message.empty()) << uri;
  }
}

// joe:2718/x@h as a password and a host: taken apart as a uri, all of it is host, port and path.
TEST(ConnectionFailures, NothingOfAnAddressInDoubtIsRepeated) {
  const TestFolder folder;
  const auto ca = MakeCertificate("DNS:ca", -10, 10, nullptr, true);
  const auto roots = folder.Write("ca.pem", ca.certificate);
  const auto check = [&](const std::string& scheme, uint16_t port, const std::string& says, const Properties& extra = {}) {
    for (const auto* path : {"/hunter2@h", "/x/hunter2%40h"}) {
      Properties properties = {{"uri", scheme + "://127.0.0.1:" + std::to_string(port) + path}, {"uid", "joe"}, {"pwd", "s3cret-pw"}, {"LoginTimeout", "20"}};
      for (const auto& [key, value] : extra) properties[key] = value;
      const auto failed = ConnectError(properties);
      EXPECT_TRUE(failed.Has(says)) << failed;
      EXPECT_FALSE(failed.Has(std::to_string(port))) << failed;
      EXPECT_FALSE(failed.Has("127.0.0.1")) << failed;
      EXPECT_FALSE(failed.Has("hunter2")) << failed;
      EXPECT_FALSE(failed.Has("the server the server")) << failed;
    }
  };
  check("http", ClosedPort(), "Cannot connect to the server: nothing accepted the connection.");
  check("chargewire", ClosedPort(), "The uri has an @ in it: if that is from a user name and password, they belong in uid and pwd");
  ScriptedListener silent(std::nullopt);
  check("http", silent.port(), "Timed out waiting for an answer from the server: ", {{"LoginTimeout", "1"}});
  check("https", silent.port(), "Timed out connecting to the server: ", {{"LoginTimeout", "1"}});
  ScriptedListener web(HttpAnswer("404 Not Found", ""));
  check("http", web.port(), "The server answered, but not as a Chargewire server does (HTTP 404). Check the host and port, and basePath.");
  check("https", web.port(), "TLS failure with the server: the server answered without TLS.");
  check("https", web.port(), "Cannot set up TLS for the server: the trustedCerts file /no/such.pem does not exist.", {{"trustedCerts", "/no/such.pem"}});
  ScriptedListener other(HttpAnswer("200 OK", ""), MakeCertificate("DNS:other.example", -1, 1, &ca));
  check("https", other.port(), "the server's certificate is not for the host in the uri. Set host to a name the certificate is for", {{"trustedCerts", roots}});
  check("https", other.port(), "TLS failure with the server: the server's certificate is not trusted");
  ScriptedListener common_name(HttpAnswer("200 OK", ""), MakeCertificate("", -1, 1, &ca, false, "127.0.0.1"));
  check("https", common_name.port(), "names the host in the uri only as its Common Name, which does not count for an IP address", {{"trustedCerts", roots}});
  // A server that repeats the address, in its text or its code.
  std::string port;
  std::atomic<int> tries = 0;
  StubServer echoes([&](const std::string& method, const std::string& path, int) -> Answer {
    if (method == "GET") return Serving(method, "/chargewire");
    const std::string address = "http://127.0.0.1:" + port + path;
    return {403, "application/problem+json", R"({"status":403,"code":")" + (tries++ % 2 == 0 ? "refused" : address) + R"(","detail":")" + address + R"("})", {}};
  });
  port = echoes.Properties().at("port");
  check("http", static_cast<uint16_t>(std::stoi(port)), "refused");
}

TEST(ConnectionFailures, WhatAServerRepeatsOfASecretIsNotShown) {
  StubServer echoes([](const std::string& method, const std::string& path, int) -> Answer {
    if (path != kToken) return Serving(method, path);
    return {401, "application/problem+json", R"({"status":401,"code":"invalid_credentials","detail":"no user joe with s3cret-pw"})", {}};
  });
  EXPECT_TRUE(ConnectError(echoes.Properties({{"pwd", "s3cret-pw"}})).Has("no user joe with ***"));
}

TEST(ConnectionFailures, AFirstConnectionTheNetworkDropsIsMadeAgain) {
  StubServer stub([](const std::string& method, const std::string& path, int) { return Serving(method, path); });
  stub.DropConnections(1);
  ChargewireConnection connection(odbcabstraction::V_3);
  std::vector<std::string> missing;
  EXPECT_NO_THROW(connection.Connect(stub.Properties({{"LoginTimeout", "20"}}), missing));
  connection.Close();
}

TEST(ConnectionFailures, EncryptionIsNotBlamedOnceTheServerAnswered) {
  const ShortSignInWait wait(1s);
  for (const bool drops : {false, true}) {
    for (const std::string& failing : {std::string(kToken), std::string(kSessions)}) {
      std::atomic<bool> stop = false;
      StubServer stub([&](const std::string& method, const std::string& path, int) {
        Answer answer = Serving(method, path);
        if (path != failing) return answer;
        while (!drops && !stop) std::this_thread::sleep_for(10ms);
        answer.drop = true;
        return answer;
      });
      const auto failed = ConnectError(stub.Properties({{"LoginTimeout", "1"}}));
      stop = true;
      EXPECT_EQ(failed.state, "08S01") << failed;
      EXPECT_FALSE(failed.Has("useEncryption")) << failed;
      EXPECT_TRUE(failed.Has(drops ? "broke before the end of the server's answer" : "the server is there, but did not finish an answer in time")) << failed;
      EXPECT_EQ(failed.Has("LoginTimeout"), !drops) << failed;
      EXPECT_LE(stub.Count("POST", failing), drops ? 2 : 1) << "a request that timed out was sent again";
    }
  }
}

TEST(ConnectionFailures, AServerThatKeepsResumingNamesTheOption) {
  StubServer stub([](const std::string& method, const std::string& path, int) { return method == "POST" ? Resuming("1") : Serving(method, path); });
  const auto failed = ConnectError(stub.Properties({{"ResumeTimeout", "0"}}));
  EXPECT_EQ(failed.state, "HYT01");
  EXPECT_EQ(failed.message.find("the server is resuming"), 0u) << failed;
  EXPECT_TRUE(failed.Has("ResumeTimeout sets how many seconds")) << failed;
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
  // A token needs neither.
  StubServer no_token([](const std::string& method, const std::string& path, int) -> Answer {
    if (path != kSessions) return Serving(method, path);
    return {401, "application/problem+json", R"({"status":401,"code":"unauthorized","detail":"bad token"})", {}};
  });
  auto with_token = no_token.Properties({{"token", "s3cret"}});
  with_token.erase("uid");
  with_token.erase("pwd");
  const auto refused = ConnectError(with_token);
  EXPECT_EQ(refused.message.find("bad token (server http://127.0.0.1:"), 0u) << refused;
  EXPECT_FALSE(refused.Has("was given")) << refused;
}

// The token goes in a request header, where a line break ends the header and starts another.
TEST(ConnectionFailures, ATokenThatWouldBreakItsHeaderIsNotSent) {
  std::mutex mutex;
  std::string sent;
  StubServer stub([&](const std::string& method, const std::string& path, int) {
    std::lock_guard lock(mutex);
    if (path == kSessions && method == "POST") sent = StubServer::CurrentAuthorization();
    return Serving(method, path);
  });
  for (const auto* auth : {"token", "access_token", "basic"}) {
    for (const auto* token : {"s3cret\nmore", "s3cret\r\nX-Added: 1", "\ns3cret", "s3cret\tmore", "s3cret\x01", "s3cret\x7Fmore"}) {
      const auto refused = ConnectError(stub.Properties({{"authType", auth}, {"token", token}}));
      EXPECT_EQ(refused.state, "28000") << refused;
      EXPECT_EQ(refused.message.find("token has a line break or another control character in it, so it was not sent."), 0u) << refused;
      EXPECT_FALSE(refused.Has("more") || refused.Has("Added")) << refused;
    }
    // What is read from a file ends in a line break, or a space: the released driver connected with some of these.
    for (const auto* end : {"", " ", "\t", "\r\n", "\n", " \n\n"}) {
      ChargewireConnection connection(odbcabstraction::V_3);
      std::vector<std::string> missing;
      EXPECT_NO_THROW(connection.Connect(stub.Properties({{"authType", auth}, {"token", std::string("a-token") + end}}), missing));
      connection.Close();
      std::lock_guard lock(mutex);
      EXPECT_EQ(sent, "Bearer a-token");
      sent.clear();
    }
  }
}

// A password goes in the request's body, where any character may stand: it is sent as it was given.
TEST(ConnectionFailures, APasswordIsSentAsItWasGiven) {
  StubServer echoes([](const std::string& method, const std::string& path, int) -> Answer {
    if (path != kToken) return Serving(method, path);
    return {401, "application/problem+json", R"({"status":401,"code":"invalid_credentials","detail":"no user joe with s3cret-pw"})", {}};
  });
  const auto failed = ConnectError(echoes.Properties({{"pwd", "s3cret-pw\nmore "}}));  // checks for s3cret
  EXPECT_TRUE(failed.Has("no user joe with ***")) << failed;
  EXPECT_TRUE(failed.Has("The password or token has a line break in it")) << failed;
  EXPECT_NE(echoes.Body("POST", kToken).find(R"("password":"s3cret-pw\nmore ")"), std::string::npos);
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
}

TEST(UnknownOptions, TheRestOfAnUnbracedPasswordIsNotShown) {
  // Not even when it looks like a name: pwd=ab;s3cretTwo=x.
  const auto warnings = Warnings({{"s3cret$rest", ""}, {"s3cretTwo", "x"}, {"Hunter2", "x"}});
  ASSERT_EQ(warnings.size(), 1u) << "one warning, once";
  EXPECT_EQ(warnings[0].first, "01S00");
  EXPECT_EQ(warnings[0].second.find("s3cret"), std::string::npos) << warnings[0].second;
  EXPECT_EQ(warnings[0].second.find("Hunter2"), std::string::npos) << warnings[0].second;
  EXPECT_NE(warnings[0].second.find("An unknown connection option was ignored."), std::string::npos) << warnings[0].second;
  EXPECT_NE(warnings[0].second.find("contains ; or other special characters in braces, as in pwd={value}"), std::string::npos) << warnings[0].second;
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

TEST(UriParameters, AnUnknownOneIsToldTheOneThereIs) {
  const auto message = UriError("chargewire://h?tsl=false");
  EXPECT_NE(message.find("it has a parameter that is not known. The only one is tls (tls=false for a server without TLS)"), std::string::npos) << message;
  EXPECT_EQ(message.find("tsl"), std::string::npos) << message;
}
TEST(UriParameters, AConnectionOptionIsSentToItsPlace) {
  const auto message = UriError("chargewire://h?trustedCerts=/s3cret/ca.pem");
  EXPECT_NE(message.find("trustedCerts is a connection option, not part of the URI: put it after the URI and a semicolon"), std::string::npos) << message;
  EXPECT_EQ(message.find("s3cret"), std::string::npos) << message;
}
TEST(UriParameters, HttpAndHttpsTakeNone) {
  const auto message = UriError("https://h?tls=false");
  EXPECT_NE(message.find("tls is not one of its parameters. https:// takes none"), std::string::npos) << message;
}
TEST(UriParameters, ACredentialIsNotShown) {
  for (const auto* uri : {"chargewire://h?s3cret", "chargewire://joe:pw?s3cret=1@h", "chargewire://h?a%24s3cret=1"}) {
    EXPECT_EQ(UriError(uri).find("s3cret"), std::string::npos) << uri;
  }
}

}  // namespace
}  // namespace driver::chargewire_odbc
