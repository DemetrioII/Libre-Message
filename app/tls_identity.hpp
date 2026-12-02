#pragma once

#include <expected>
#include <filesystem>

enum class TlsIdentityError {
  IncompletePair,
  IoError,
  GenerationFailed,
  InvalidCertificateOrKey,
  KeyMismatch,
};

// Creates a self-signed P-256 identity only when both paths are absent.
// Existing identities are validated and retained. The private key is stored
// with owner-only permissions (0600).
std::expected<void, TlsIdentityError>
ensure_tls_identity(const std::filesystem::path &certificate_path,
                    const std::filesystem::path &private_key_path);
