#include "app/tls_identity.hpp"
#include "app/contact_invitation.hpp"
#include "models/public_key_fingerprint.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <openssl/pem.h>
#include <sys/stat.h>
#include <gtest/gtest.h>

namespace {

class TlsIdentityTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto pattern =
        (std::filesystem::temp_directory_path() / "tls-identity-test-XXXXXX")
            .string();
    const auto directory = ::mkdtemp(pattern.data());
    ASSERT_NE(directory, nullptr);
    directory_ = directory;
    certificate_ = directory_ / "server.crt";
    key_ = directory_ / "server.key";
  }

  void TearDown() override {
    if (!directory_.empty()) {
      std::error_code error;
      std::filesystem::remove_all(directory_, error);
      EXPECT_FALSE(error) << error.message();
    }
  }

  std::optional<PublicKeyFingerprint>
  read_fingerprint(const std::filesystem::path &path) {
    std::unique_ptr<BIO, decltype(&BIO_free)> input(
        BIO_new_file(path.c_str(), "r"), BIO_free);
    if (!input)
      return std::nullopt;
    std::unique_ptr<X509, decltype(&X509_free)> certificate(
        PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr), X509_free);
    if (!certificate)
      return std::nullopt;
    auto fingerprint = certificate_fingerprint(certificate.get());
    if (!fingerprint)
      return std::nullopt;
    return *fingerprint;
  }

  std::filesystem::path directory_;
  std::filesystem::path certificate_;
  std::filesystem::path key_;
};

TEST_F(TlsIdentityTest, FirstCallCreatesMatchingPairWithPrivatePermissions) {
  ASSERT_TRUE(ensure_tls_identity(certificate_, key_));
  ASSERT_TRUE(std::filesystem::is_regular_file(certificate_));
  ASSERT_TRUE(std::filesystem::is_regular_file(key_));

  struct stat status {};
  ASSERT_EQ(::stat(key_.c_str(), &status), 0);
  EXPECT_EQ(status.st_mode & 0777, static_cast<mode_t>(0600));

  auto invitation = make_contact_invitation("0123456789abcdef", certificate_, key_);
  ASSERT_TRUE(invitation);
  EXPECT_EQ(invitation->fingerprint, *read_fingerprint(certificate_));
}

TEST_F(TlsIdentityTest, RepeatedCallRetainsTheSameIdentity) {
  ASSERT_TRUE(ensure_tls_identity(certificate_, key_));
  const auto fingerprint_before = read_fingerprint(certificate_);
  ASSERT_TRUE(fingerprint_before);
  const auto certificate_before = std::filesystem::file_size(certificate_);
  const auto key_before = std::filesystem::file_size(key_);

  ASSERT_TRUE(ensure_tls_identity(certificate_, key_));

  EXPECT_EQ(read_fingerprint(certificate_), fingerprint_before);
  EXPECT_EQ(std::filesystem::file_size(certificate_), certificate_before);
  EXPECT_EQ(std::filesystem::file_size(key_), key_before);
  struct stat status {};
  ASSERT_EQ(::stat(key_.c_str(), &status), 0);
  EXPECT_EQ(status.st_mode & 0777, static_cast<mode_t>(0600));
}

TEST_F(TlsIdentityTest, ExistingIncompletePairIsNotRegenerated) {
  ASSERT_TRUE(ensure_tls_identity(certificate_, key_));
  const auto fingerprint_before = read_fingerprint(certificate_);
  ASSERT_TRUE(fingerprint_before);
  ASSERT_TRUE(std::filesystem::remove(key_));

  const auto result = ensure_tls_identity(certificate_, key_);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), TlsIdentityError::IncompletePair);
  EXPECT_EQ(read_fingerprint(certificate_), fingerprint_before);
  EXPECT_FALSE(std::filesystem::exists(key_));
}

TEST_F(TlsIdentityTest, ExistingMismatchedPairIsRejectedWithoutReplacement) {
  ASSERT_TRUE(ensure_tls_identity(certificate_, key_));
  const auto original_fingerprint = read_fingerprint(certificate_);
  ASSERT_TRUE(original_fingerprint);

  const auto other_certificate = directory_ / "other.crt";
  const auto other_key = directory_ / "other.key";
  ASSERT_TRUE(ensure_tls_identity(other_certificate, other_key));
  std::filesystem::copy_file(other_key, key_,
                             std::filesystem::copy_options::overwrite_existing);

  const auto result = ensure_tls_identity(certificate_, key_);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), TlsIdentityError::KeyMismatch);
  EXPECT_EQ(read_fingerprint(certificate_), original_fingerprint);
  struct stat status {};
  ASSERT_EQ(::stat(key_.c_str(), &status), 0);
  EXPECT_EQ(status.st_mode & 0777, static_cast<mode_t>(0600));
}

TEST_F(TlsIdentityTest, InvalidExistingFilesAreRejectedWithoutReplacement) {
  {
    std::ofstream cert(certificate_);
    std::ofstream key(key_);
    ASSERT_TRUE(cert);
    ASSERT_TRUE(key);
    cert << "not a certificate";
    key << "not a private key";
  }
  const auto cert_before = std::filesystem::file_size(certificate_);
  const auto key_before = std::filesystem::file_size(key_);

  const auto result = ensure_tls_identity(certificate_, key_);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), TlsIdentityError::InvalidCertificateOrKey);
  EXPECT_EQ(std::filesystem::file_size(certificate_), cert_before);
  EXPECT_EQ(std::filesystem::file_size(key_), key_before);
}

TEST_F(TlsIdentityTest, MissingParentDirectoryReturnsIoError) {
  const auto absent_certificate = directory_ / "missing" / "server.crt";
  const auto absent_key = directory_ / "missing" / "server.key";
  const auto result = ensure_tls_identity(absent_certificate, absent_key);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), TlsIdentityError::IoError);
}

} // namespace
