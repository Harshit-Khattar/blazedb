#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace blazedb {

// Users and their passwords, like Redis ACL. BlazeDB has one user, "default", as a new
// Redis server has. It starts with the "nopass" flag: every new connection is logged in
// as "default" with no password. After a password is set, new connections must send AUTH.
class AccessControl {
public:
    static constexpr std::string_view kDefaultUser = "default";

    struct User {
        // Any password (or none) is accepted.
        bool nopass = true;
        // The SHA-256 hashes of the passwords, as hex. Never the passwords themselves.
        std::vector<std::string> password_hashes;
    };

    // The user with this name, or nullptr.
    const User* find_user(std::string_view name) const;

    // Applies ACL SETUSER rules to a user:
    //   >password   add a password (this also removes nopass)
    //   <password   remove a password
    //   nopass      accept any password, and forget all passwords
    //   resetpass   forget all passwords, and remove nopass (nobody can log in)
    // Returns the error text, or nullopt if all rules were valid. On an error, no rule
    // is applied.
    std::optional<std::string> set_user(std::string_view name, std::span<const std::string> rules);

    // True if `password` is valid for `name`.
    bool check_password(std::string_view name, std::string_view password) const;

private:
    User default_user_;
};

}  // namespace blazedb
