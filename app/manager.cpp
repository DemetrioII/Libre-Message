#include "app/manager.hpp"
#include "app/tls_identity.hpp"
#include "models/message_codec.hpp"
#include <expected>
#include <fstream>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <vector>

static constexpr const char *kUserIdFile = "user_id";
static constexpr const char *kTrustedContactsFile = "trusted_contacts";

static std::string_view ensure_identity_before_peer(std::string_view host,
                                                   bool use_tls) {
  if (use_tls && !ensure_tls_identity("server.crt", "server.key"))
    throw std::runtime_error("Cannot create or validate TLS identity");
  return host;
}

static bool is_valid_user_id(const std::vector<std::byte> &id) {
  for (std::byte b : id) {
    const char c = static_cast<char>(b);
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  }
  return true;
}

static SessionInfo load_or_create_session() {
  std::ifstream in(kUserIdFile, std::ios::binary);
  if (in) {
    std::vector<std::byte> id(SessionInfo::kSessionIdSize);
    in.read(reinterpret_cast<char *>(id.data()),
            static_cast<std::streamsize>(id.size()));
    if (in.gcount() == static_cast<std::streamsize>(id.size()) &&
        is_valid_user_id(id)) {
      spdlog::info("loaded user id from {}", kUserIdFile);
      return SessionInfo{std::move(id)};
    }
  }

  SessionInfo session = SessionInfo::generate();
  std::ofstream out(kUserIdFile, std::ios::binary | std::ios::trunc);
  if (out)
    out.write(reinterpret_cast<const char *>(session.session_id.data()),
              session.session_id.size());
  spdlog::info("generated new user id in {}", kUserIdFile);
  return session;
}

Manager::Manager(std::string_view host, uint16_t port, int version,
                 bool use_tls)
    : session_info_(load_or_create_session()),
      peer_net_(ensure_identity_before_peer(host, use_tls), port, version,
                use_tls) {
  for (std::byte b : session_info_.session_id)
    sender_id_.push_back(static_cast<char>(b));

  std::error_code file_error;
  const bool has_contacts =
      std::filesystem::exists(kTrustedContactsFile, file_error);
  if (file_error ||
      (has_contacts && !trusted_contacts_.load(kTrustedContactsFile)))
    throw std::runtime_error("Cannot load trusted contacts file");

  peer_net_.set_sender_id(sender_id_);
  peer_net_.set_disconnect_handler([this](ConnectionId id) {
    std::lock_guard<std::mutex> lock{authentication_mutex_};
    authenticated_peers_.erase(id);
    connection_manager_.unregister_by_id(id);
    spdlog::info("removed recipient mapping for connection_id={}", id);
  });
  peer_net_.set_message_handler([this](ConnectionId id, MessageModel message) {
    if (message.is_handshake()) {
      std::string rejection;
      {
        std::lock_guard<std::mutex> lock{authentication_mutex_};
        const std::string claimed_id{message.handshake_sender_id()};
        if (authenticated_peers_.contains(id)) {
          rejection = "repeated handshake";
        } else if (claimed_id == sender_id_ ||
                   message.proto().sender_id() != claimed_id) {
          rejection = "invalid handshake identity";
        } else if (const auto verified = verify_peer(id, claimed_id); !verified) {
          switch (verified.error()) {
          case PeerAuthenticationError::FingerprintUnavailable:
            rejection = "TLS fingerprint unavailable";
            break;
          case PeerAuthenticationError::UnknownContact:
            rejection = "unknown contact";
            break;
          case PeerAuthenticationError::KeyMismatch:
            rejection = "key mismatch";
            break;
          }
        } else {
          authenticated_peers_.emplace(id, claimed_id);
          connection_manager_.register_connection(claimed_id, id);
          spdlog::info("registered peer with id={} on connection_id={} (authenticated)",
                       claimed_id, id);
          return;
        }
      }
      spdlog::warn("peer authentication rejected on connection_id={}: {}", id, rejection);
      peer_net_.disconnect(id);
      return;
    }

    std::string rejection;
    {
      std::lock_guard<std::mutex> lock{authentication_mutex_};
      const auto peer = authenticated_peers_.find(id);
      if (peer == authenticated_peers_.end())
        rejection = "message before authentication";
      else if (message.proto().sender_id() != peer->second)
        rejection = "sender identity mismatch";
      else if (!message.is_text())
        rejection = "unsupported message type";
    }
    if (!rejection.empty()) {
      spdlog::warn("peer message rejected on connection_id={}: {}", id, rejection);
      peer_net_.disconnect(id);
      return;
    }
    if (message.is_for(session_info_.session_id))
      spdlog::info("message from {} for me: {}", message.proto().sender_id(),
                   message.text());
    else
      spdlog::warn("dropping message not addressed to me");
  });
}

std::expected<void, ManagerError> Manager::connect(std::string_view host,
                                                   uint16_t port, int version) {
  ConnectionId id = peer_net_.connect(host, port, version);
  if (id == kInvalidConnectionId)
    return std::unexpected(ManagerError::ConnectFailed);

  return {};
}

void Manager::send(const MessageModel &message) {

  auto id = connection_manager_.find_id(message.proto().recipient_id());
  if (!id) {
    spdlog::warn("no connection registered for recipient");
    return;
  }
  {
    std::lock_guard<std::mutex> lock(send_mutex_);
    auto data = MessageCodec::encode(message);
    peer_net_.send_data(*id, data);
  }
}

void Manager::run_event_loop() { peer_net_.run_event_loop(); }

std::expected<void, ContactError>
Manager::export_contact(const std::filesystem::path &png) const {
  const auto invitation = own_contact();
  if (!invitation)
    return std::unexpected(invitation.error());
  return write_contact_qr(*invitation, png);
}

std::expected<void, ContactError>
Manager::trust_contact(const ContactInvitation &invitation) {
  if (!invitation.encode())
    return std::unexpected(ContactError::InvalidInvitation);
  if (invitation.user_id == sender_id_)
    return std::unexpected(ContactError::SelfContact);

  const auto previous = trusted_contacts_.find(invitation.user_id);
  const auto added =
      trusted_contacts_.add(invitation.user_id, invitation.fingerprint);
  if (!added)
    return std::unexpected(ContactError::KeyConflict);
  if (!trusted_contacts_.save(kTrustedContactsFile)) {
    if (!previous)
      trusted_contacts_.remove(invitation.user_id);
    return std::unexpected(ContactError::IoError);
  }
  return {};
}

void Manager::send(std::string_view recipient_id, std::string &&msg_to_send) {
  libre_message::Message message;
  message.set_id("demo");
  message.set_sender_id(
      reinterpret_cast<const char *>(session_info_.session_id.data()),
      session_info_.session_id.size());
  message.set_recipient_id(recipient_id.data(), recipient_id.size());
  message.mutable_text()->set_text(msg_to_send);
  message.set_timestamp(0);
  send(MessageModel(std::move(message)));
}

std::expected<ContactInvitation, ContactError> Manager::own_contact() const {
  return make_contact_invitation(sender_id_, "server.crt", "server.key");
}

std::expected<ContactCheckResult, ContactError>
Manager::check_contact(std::string_view user_id,
                       std::string_view fingerprint) const {
  const std::string text =
      "libremessage://contact?v=1&id=" + std::string(user_id) +
      "&spki_sha256=" + std::string(fingerprint);

  const auto parsed = ContactInvitation::parse(text);
  if (!parsed.has_value())
    return std::unexpected(ContactError::InvalidInvitation);

  auto trusted_contact = trusted_contacts_.find(user_id);
  if (!trusted_contact)
    return ContactCheckResult::UnknownContact;

  if (trusted_contact == parsed->fingerprint) {
    return ContactCheckResult::Match;
  } else {
    return ContactCheckResult::KeyMismatch;
  }
}

std::expected<void, PeerAuthenticationError>
Manager::verify_peer(ConnectionId connection_id,
                     std::string_view claimed_user_id) {
  const auto fingerprint = peer_net_.peer_fingerprint(connection_id);

  if (!fingerprint.has_value()) {
    return std::unexpected(PeerAuthenticationError::FingerprintUnavailable);
  }

  const auto trusted = trusted_contacts_.find(claimed_user_id);

  if (!trusted.has_value()) {
    return std::unexpected(PeerAuthenticationError::UnknownContact);
  }

  if (*trusted != *fingerprint) {
    return std::unexpected(PeerAuthenticationError::KeyMismatch);
  }

  return {};
}
