// Copyright (C) 2026 GizmoData LLC. Apache-2.0.
// What a person reads when a connection fails: what is wrong, with which server, and which of
// this driver's options to change. The SQLSTATE is chosen elsewhere (ThrowChargewireErrors).
#pragma once
#include <chargewire/client.hpp>
#include <odbcabstraction/spi/connection.h>

#include <optional>
#include <string>
#include <vector>

namespace driver::chargewire_odbc {

// What the connection was asked to do, as far as an explanation needs it. No password or token.
struct ConnectionTarget {
  std::string host;
  uint16_t port = 0;
  bool tls = true;
  std::string base_path;
  std::string trusted_certs;
  std::string client_certificate;
  std::string client_key;
  std::string auth_type;       // lower case
  bool from_uri = false;       // a uri property was given
  bool gave_user = false;
  bool gave_password = false;
  bool gave_token = false;
  // The server answered before (its discovery, on a lazy connect): its address and
  // encryption are right. The client library knows it too (Error::answered).
  bool answered = false;

  // The address came from a uri whose shape is not certain (it has an @): any of host, port and
  // base_path may be part of a credential.
  bool host_in_doubt = false;
  // What the user gave to sign in with: taken out of any text a server or library sends.
  std::vector<std::string> secrets;

  // https://db.example.com:31337, or "the server" when the host is in doubt or isn't one (a URL,
  // user:password@host): then neither it nor the port is repeated.
  std::string Origin() const;
  bool ShowsHost() const;
};

// The message for an error while connecting. Never repeats a credential or another server's page.
std::string ExplainConnectionError(const chargewire::client::Error& error, const ConnectionTarget& target);
// What a server or library said, on one line and without what the user gave as a secret; nothing when
// it repeats an address that is in doubt.
std::string CleanText(std::string text, const ConnectionTarget& target);
// What is wrong with a host that no name server should be asked for (a URL, user:password@host), or
// nothing.
std::optional<std::string> HostProblem(const ConnectionTarget& target);
// What is wrong with trustedCerts, clientCertificate or clientKey, or nothing.
std::optional<std::string> TlsFileProblem(const ConnectionTarget& target);

// The warning for a connection option this driver doesn't have, or nothing: it has it, or it is
// one that driver managers and tools add for themselves. Never shows the option's value, and its
// name only when it is close to one there is: the rest of a password with an unbraced ';' looks
// like an option too.
std::optional<std::string> UnknownOptionWarning(const std::string& name);
// Whether `name` is one of the driver's connection options, in any case.
bool IsConnectionOption(const std::string& name);

}  // namespace driver::chargewire_odbc
