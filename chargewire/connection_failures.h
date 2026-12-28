// Copyright (C) 2026 GizmoData LLC. Apache-2.0.
// What a person reads when a connection fails: what is wrong, with which server, and which of
// this driver's options to change. The SQLSTATE is chosen elsewhere (ThrowChargewireErrors).
#pragma once
#include <chargewire/client.hpp>
#include <odbcabstraction/spi/connection.h>

#include <optional>
#include <string>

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
  bool gave_password = false;  // or a token
  // The server answered before (its discovery, on a lazy connect): its address and
  // encryption are right.
  bool answered = false;

  std::string Origin() const;  // https://db.example.com:31337
};

// The message for an error while connecting. Never repeats a credential or another server's page.
std::string ExplainConnectionError(const chargewire::client::Error& error, const ConnectionTarget& target);
// What is wrong with trustedCerts, clientCertificate or clientKey, or nothing.
std::optional<std::string> TlsFileProblem(const ConnectionTarget& target);

// The warning for a connection option this driver doesn't have, or nothing: it has it, or it is
// one that driver managers and tools add for themselves. Never shows the option's value.
std::optional<std::string> UnknownOptionWarning(const std::string& name);
// Whether `name` is one of the driver's connection options, in any case.
bool IsConnectionOption(const std::string& name);

}  // namespace driver::chargewire_odbc
