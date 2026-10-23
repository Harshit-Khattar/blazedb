// The commands for users and passwords: ACL WHOAMI, ACL GETUSER and ACL SETUSER.

#include <span>
#include <string>
#include <vector>

#include "command_helpers.hpp"
#include "commands.hpp"
#include "resp.hpp"

namespace blazedb {

// ACL WHOAMI | ACL GETUSER <user> | ACL SETUSER <user> [rule ...]
std::string CommandExecutor::acl(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() < 2) {
        return wrong_number_of_arguments("acl");
    }
    std::string subcommand = to_upper(arguments[1]);

    if (subcommand == "WHOAMI") {
        if (arguments.size() != 2) {
            return wrong_number_of_arguments("acl|whoami");
        }
        auto user = users_.find(client);
        return resp::bulk_string(user != users_.end() ? user->second : std::string(AccessControl::kDefaultUser));
    }

    if (subcommand == "GETUSER") {
        if (arguments.size() != 3) {
            return wrong_number_of_arguments("acl|getuser");
        }
        const AccessControl::User* user = access_control_.find_user(arguments[2]);
        if (user == nullptr) {
            return resp::null_bulk_string();
        }
        std::vector<std::string> flags;
        if (user->nopass) {
            flags.push_back("nopass");
        }
        return resp::array_header(4) + resp::bulk_string("flags") + resp::array(flags) +
               resp::bulk_string("passwords") + resp::array(user->password_hashes);
    }

    if (subcommand == "SETUSER") {
        if (arguments.size() < 3) {
            return wrong_number_of_arguments("acl|setuser");
        }
        auto rules = std::span(arguments).subspan(3);
        if (std::optional<std::string> error = access_control_.set_user(arguments[2], rules)) {
            return resp::error(*error);
        }
        return resp::simple_string("OK");
    }

    return resp::error("ERR unknown subcommand '" + arguments[1] + "'. Try ACL HELP.");
}

}  // namespace blazedb
