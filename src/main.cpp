#include <cstdint>
#include <exception>
#include <iostream>

#include "server.hpp"

namespace {

constexpr std::uint16_t kDefaultPort = 6379;

}  // namespace

int main() {
    try {
        blazedb::Server server(kDefaultPort);
        std::cout << "BlazeDB is listening on port " << kDefaultPort << std::endl;

        blazedb::FileDescriptor client = server.accept_client();
        std::cout << "Client connected" << std::endl;
    } catch (const std::exception& error) {
        std::cerr << "Fatal error: " << error.what() << std::endl;
        return 1;
    }

    return 0;
}
