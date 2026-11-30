#pragma once

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <openssl/pem.h>
#include <openssl/x509.h>

namespace {

// Process-wide cwd guard for serial tests. Create before transports/peers so
// that their event-loop threads have stopped before the cwd is restored.
class TestTlsIdentity {
  std::filesystem::path previous_;
  std::filesystem::path directory_;
  bool changed_directory_ = false;

public:
  TestTlsIdentity() = default;
  TestTlsIdentity(const TestTlsIdentity &) = delete;
  TestTlsIdentity &operator=(const TestTlsIdentity &) = delete;

  bool create(long not_before_offset = 0, long not_after_offset = 3600) {
    std::error_code error;
    previous_ = std::filesystem::current_path(error);
    if (error || !directory_.empty())
      return false;
    const auto temporary = std::filesystem::temp_directory_path(error);
    if (error)
      return false;
    auto pattern = (temporary / "libremessage-tls-XXXXXX").string();
    const auto directory = ::mkdtemp(pattern.data());
    if (!directory)
      return false;
    directory_ = directory;

    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"), EVP_PKEY_free);
    std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
    if (!key || !cert || X509_set_version(cert.get(), 2) != 1 ||
        ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1) != 1 ||
        !X509_gmtime_adj(X509_getm_notBefore(cert.get()), not_before_offset) ||
        !X509_gmtime_adj(X509_getm_notAfter(cert.get()), not_after_offset) ||
        X509_set_pubkey(cert.get(), key.get()) != 1)
      return false;
    auto name = X509_get_subject_name(cert.get());
    if (X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char *>("test-identity"),
            -1, -1, 0) != 1 ||
        X509_set_issuer_name(cert.get(), name) != 1 ||
        X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0)
      return false;
    {
      std::unique_ptr<BIO, decltype(&BIO_free)> cert_file(
          BIO_new_file((directory_ / "server.crt").c_str(), "w"), BIO_free);
      std::unique_ptr<BIO, decltype(&BIO_free)> key_file(
          BIO_new_file((directory_ / "server.key").c_str(), "w"), BIO_free);
      if (!cert_file || !key_file ||
          PEM_write_bio_X509(cert_file.get(), cert.get()) != 1 ||
          PEM_write_bio_PrivateKey(key_file.get(), key.get(), nullptr, nullptr,
                                  0, nullptr, nullptr) != 1 ||
          BIO_flush(cert_file.get()) != 1 || BIO_flush(key_file.get()) != 1)
        return false;
    }
    std::filesystem::current_path(directory_, error);
    if (error)
      return false;
    changed_directory_ = true;
    return true;
  }

  const std::filesystem::path &directory() const { return directory_; }

  ~TestTlsIdentity() {
    std::error_code error;
    if (changed_directory_) {
      std::filesystem::current_path(previous_, error);
      if (error)
        return;
    }
    if (!directory_.empty())
      std::filesystem::remove_all(directory_, error);
  }
};

} // namespace
