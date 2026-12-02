#include "app/tls_identity.hpp"

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

class TemporaryFile {
public:
  explicit TemporaryFile(const std::filesystem::path &target) {
    auto pattern = target.string() + ".tmp.XXXXXX";
    fd_ = ::mkstemp(pattern.data());
    if (fd_ >= 0)
      path_ = pattern;
  }

  ~TemporaryFile() {
    if (fd_ >= 0)
      ::close(fd_);
    if (!path_.empty())
      ::unlink(path_.c_str());
  }

  TemporaryFile(const TemporaryFile &) = delete;
  TemporaryFile &operator=(const TemporaryFile &) = delete;

  int fd() const { return fd_; }
  const std::string &path() const { return path_; }

  bool sync_and_close() {
    if (fd_ < 0)
      return false;
    const bool synced = ::fsync(fd_) == 0;
    const bool closed = ::close(fd_) == 0;
    fd_ = -1;
    return synced && closed;
  }

  void release() { path_.clear(); }

private:
  int fd_ = -1;
  std::string path_;
};

std::expected<void, TlsIdentityError>
validate_identity(const std::filesystem::path &certificate_path,
                  const std::filesystem::path &private_key_path) {
  const auto certificate_name = certificate_path.string();
  const auto key_name = private_key_path.string();
  std::unique_ptr<BIO, decltype(&BIO_free)> certificate_file(
      BIO_new_file(certificate_name.c_str(), "r"), BIO_free);
  std::unique_ptr<BIO, decltype(&BIO_free)> key_file(
      BIO_new_file(key_name.c_str(), "r"), BIO_free);
  if (!certificate_file || !key_file)
    return std::unexpected(TlsIdentityError::IoError);

  std::unique_ptr<X509, decltype(&X509_free)> certificate(
      PEM_read_bio_X509(certificate_file.get(), nullptr, nullptr, nullptr), X509_free);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> private_key(
      PEM_read_bio_PrivateKey(key_file.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
  if (!certificate || !private_key)
    return std::unexpected(TlsIdentityError::InvalidCertificateOrKey);
  if (X509_check_private_key(certificate.get(), private_key.get()) != 1)
    return std::unexpected(TlsIdentityError::KeyMismatch);

  // Existing identities also receive the owner-only mode guarantee.
  if (::chmod(private_key_path.c_str(), S_IRUSR | S_IWUSR) != 0)
    return std::unexpected(TlsIdentityError::IoError);
  return {};
}

std::expected<std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>, TlsIdentityError>
generate_private_key() {
  std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
      EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr), EVP_PKEY_CTX_free);
  if (!context || EVP_PKEY_keygen_init(context.get()) <= 0 ||
      EVP_PKEY_CTX_set_group_name(context.get(), "prime256v1") <= 0)
    return std::unexpected(TlsIdentityError::GenerationFailed);

  EVP_PKEY *key = nullptr;
  if (EVP_PKEY_generate(context.get(), &key) <= 0 || !key)
    return std::unexpected(TlsIdentityError::GenerationFailed);
  return std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>(key, EVP_PKEY_free);
}

std::expected<std::unique_ptr<X509, decltype(&X509_free)>, TlsIdentityError>
generate_certificate(EVP_PKEY *key) {
  std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new(), X509_free);
  if (!certificate || X509_set_version(certificate.get(), 2) != 1 ||
      ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1) != 1 ||
      !X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60) ||
      !X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 10L * 365 * 24 * 60 * 60) ||
      X509_set_pubkey(certificate.get(), key) != 1)
    return std::unexpected(TlsIdentityError::GenerationFailed);

  X509_NAME *name = X509_get_subject_name(certificate.get());
  static constexpr unsigned char kCommonName[] = "libremessage local identity";
  if (!name || X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, kCommonName,
                                          -1, -1, 0) != 1 ||
      X509_set_issuer_name(certificate.get(), name) != 1 ||
      X509_sign(certificate.get(), key, EVP_sha256()) <= 0)
    return std::unexpected(TlsIdentityError::GenerationFailed);
  return certificate;
}

std::expected<void, TlsIdentityError>
write_new_identity(const std::filesystem::path &certificate_path,
                   const std::filesystem::path &private_key_path) {
  auto key = generate_private_key();
  if (!key)
    return std::unexpected(key.error());
  auto certificate = generate_certificate(key->get());
  if (!certificate)
    return std::unexpected(certificate.error());

  TemporaryFile certificate_temp(certificate_path);
  TemporaryFile key_temp(private_key_path);
  if (certificate_temp.fd() < 0 || key_temp.fd() < 0)
    return std::unexpected(TlsIdentityError::IoError);

  std::unique_ptr<BIO, decltype(&BIO_free)> certificate_bio(
      BIO_new_fd(certificate_temp.fd(), BIO_NOCLOSE), BIO_free);
  std::unique_ptr<BIO, decltype(&BIO_free)> key_bio(
      BIO_new_fd(key_temp.fd(), BIO_NOCLOSE), BIO_free);
  if (!certificate_bio || !key_bio ||
      PEM_write_bio_X509(certificate_bio.get(), certificate->get()) != 1 ||
      PEM_write_bio_PrivateKey(key_bio.get(), key->get(), nullptr, nullptr, 0,
                               nullptr, nullptr) != 1 ||
      BIO_flush(certificate_bio.get()) != 1 || BIO_flush(key_bio.get()) != 1)
    return std::unexpected(TlsIdentityError::GenerationFailed);
  certificate_bio.reset();
  key_bio.reset();
  if (!certificate_temp.sync_and_close() || !key_temp.sync_and_close())
    return std::unexpected(TlsIdentityError::IoError);

  // Publish the certificate first and the private key second. The key path is
  // the commit marker; an interrupted first-time setup is detected as a partial
  // pair and is never silently regenerated over.
  if (::rename(certificate_temp.path().c_str(), certificate_path.c_str()) != 0)
    return std::unexpected(TlsIdentityError::IoError);
  certificate_temp.release();
  if (::rename(key_temp.path().c_str(), private_key_path.c_str()) != 0) {
    ::unlink(certificate_path.c_str());
    return std::unexpected(TlsIdentityError::IoError);
  }
  key_temp.release();

  const auto parent = private_key_path.parent_path().empty()
                          ? std::filesystem::path(".")
                          : private_key_path.parent_path();
  const int directory_fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY);
  if (directory_fd < 0)
    return std::unexpected(TlsIdentityError::IoError);
  const bool synced = ::fsync(directory_fd) == 0;
  const bool closed = ::close(directory_fd) == 0;
  if (!synced || !closed)
    return std::unexpected(TlsIdentityError::IoError);
  return {};
}

} // namespace

std::expected<void, TlsIdentityError>
ensure_tls_identity(const std::filesystem::path &certificate_path,
                    const std::filesystem::path &private_key_path) {
  std::error_code certificate_error;
  std::error_code key_error;
  const bool certificate_exists = std::filesystem::exists(certificate_path, certificate_error);
  const bool key_exists = std::filesystem::exists(private_key_path, key_error);
  if (certificate_error || key_error)
    return std::unexpected(TlsIdentityError::IoError);
  if (certificate_exists != key_exists)
    return std::unexpected(TlsIdentityError::IncompletePair);
  if (certificate_exists)
    return validate_identity(certificate_path, private_key_path);

  auto created = write_new_identity(certificate_path, private_key_path);
  if (!created)
    return created;
  return validate_identity(certificate_path, private_key_path);
}
