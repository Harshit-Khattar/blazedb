#include "access_control.hpp"

#include <algorithm>

#include "sha256.hpp"

namespace blazedb {

namespace {

// Compares two hashes in a time that does not depend on where they first differ, so a
// client cannot find a hash byte by byte by measuring how fast AUTH fails.
bool equal_in_constant_time(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;  // The size of a SHA-256 hex hash is no secret.
    }
    unsigned char difference = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        difference |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return difference == 0;
}

}  // namespace

const AccessControl::User* AccessControl::find_user(std::string_view name) const {
    return name == kDefaultUser ? &default_user_ : nullptr;
}

std::optional<std::string> AccessControl::set_user(std::string_view name, std::span<const std::string> rules) {
    if (name != kDefaultUser) {
        return "ERR BlazeDB has only the 'default' user";
    }

    // Work on a copy, so that an invalid rule changes nothing.
    User user = default_user_;
    for (const std::string& rule : rules) {
        if (rule.starts_with('>')) {
            std::string hash = sha256_hex(std::string_view(rule).substr(1));
            if (std::ranges::find(user.password_hashes, hash) == user.password_hashes.end()) {
                user.password_hashes.push_back(std::move(hash));
            }
            user.nopass = false;
        } else if (rule.starts_with('<')) {
            std::string hash = sha256_hex(std::string_view(rule).substr(1));
            auto found = std::ranges::find(user.password_hashes, hash);
            if (found == user.password_hashes.end()) {
                return "ERR Error in ACL SETUSER modifier '" + rule + "': no such password";
            }
            user.password_hashes.erase(found);
        } else if (rule == "nopass") {
            user.nopass = true;
            user.password_hashes.clear();
        } else if (rule == "resetpass") {
            user.nopass = false;
            user.password_hashes.clear();
        } else {
            return "ERR Error in ACL SETUSER modifier '" + rule + "': Syntax error";
        }
    }
    default_user_ = std::move(user);
    return std::nullopt;
}

bool AccessControl::check_password(std::string_view name, std::string_view password) const {
    const User* user = find_user(name);
    if (user == nullptr) {
        return false;
    }
    if (user->nopass) {
        return true;
    }
    std::string hash = sha256_hex(password);
    bool matches = false;
    for (const std::string& stored : user->password_hashes) {
        matches |= equal_in_constant_time(hash, stored);  // No early exit: same time for each.
    }
    return matches;
}

}  // namespace blazedb
