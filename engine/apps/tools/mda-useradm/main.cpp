// mda-useradm — manage user roles and forgotten passwords from the command line (ADR-0019).
//
//   mda-useradm [--config config/mda.yaml] list
//   mda-useradm [--config config/mda.yaml] grant-admin <username>
//   mda-useradm [--config config/mda.yaml] revoke-admin <username>
//   mda-useradm [--config config/mda.yaml] set-password <username>
//
// Roles and password resets happen only here, by someone with access to this machine and the
// app DB, never through the web API: a stolen browser session cannot make itself admin or
// take over an account. set-password reads the new password from the terminal, unechoed,
// so it stays out of the shell history and the process list.

#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <termios.h>
#include <unistd.h>

#include <mda/admin/admin.hpp>
#include <mda/appdb/schema.hpp>
#include <mda/auth/auth_service.hpp>
#include <mda/runtime/config.hpp>
#include <mda/storage/database.hpp>

namespace {

using namespace mda;

int usage() {
    std::fprintf(stderr,
                 "usage: mda-useradm [--config FILE] list\n"
                 "       mda-useradm [--config FILE] grant-admin <username>\n"
                 "       mda-useradm [--config FILE] revoke-admin <username>\n"
                 "       mda-useradm [--config FILE] set-password <username>\n");
    return 2;
}

/// One line from the terminal with echo off; nullopt if stdin isn't a terminal or ends.
std::optional<std::string> read_hidden(const char* prompt) {
    termios saved{};
    if (isatty(STDIN_FILENO) == 0 || tcgetattr(STDIN_FILENO, &saved) != 0) {
        return std::nullopt;
    }
    termios hidden = saved;
    hidden.c_lflag &= ~static_cast<tcflag_t>(ECHO);
    std::fputs(prompt, stdout);
    std::fflush(stdout);
    (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden);
    std::string line;
    const bool read = static_cast<bool>(std::getline(std::cin, line));
    (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
    std::fputs("\n", stdout);
    if (!read) {
        return std::nullopt;
    }
    return line;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string_view> args;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--config") {
            ++i;  // value consumed by config_path_from_args
            continue;
        }
        args.push_back(arg);
    }
    if (args.empty()) {
        return usage();
    }

    const auto config = runtime::load_config(runtime::config_path_from_args(argc, argv));
    if (!config) {
        std::fprintf(stderr, "error: %s\n", config.error().c_str());
        return 1;
    }
    auto db = storage::Database::open(config->database.path);
    if (!db) {
        std::fprintf(stderr, "error: cannot open %s: %s\n", config->database.path.c_str(),
                     db.error().message.c_str());
        return 1;
    }
    if (auto migrated = db->migrate(appdb::migrations()); !migrated) {
        std::fprintf(stderr, "error: migrating: %s\n", migrated.error().message.c_str());
        return 1;
    }

    const std::string_view command = args[0];
    if (command == "list" && args.size() == 1) {
        const std::int64_t now = auth::system_clock_seconds();
        const auto users = admin::list_users(*db, admin::ist_day(now), now - 30 * 86'400);
        if (!users) {
            std::fprintf(stderr, "error: %s\n", users.error().message.c_str());
            return 1;
        }
        std::printf("%-6s %-24s %-6s %s\n", "ID", "USERNAME", "ROLE", "ACTIVE SESSIONS");
        for (const auto& user : *users) {
            std::printf("%-6lld %-24s %-6s %lld\n", static_cast<long long>(user.id),
                        user.username.c_str(), user.role.c_str(),
                        static_cast<long long>(user.active_sessions));
        }
        return 0;
    }
    if ((command == "grant-admin" || command == "revoke-admin") && args.size() == 2) {
        const std::string username = auth::AuthService::normalize_username(args[1]);
        const std::string_view role = command == "grant-admin" ? "admin" : "user";
        const auto changed = admin::set_role(*db, username, role);
        if (!changed) {
            std::fprintf(stderr, "error: %s\n", changed.error().message.c_str());
            return 1;
        }
        if (!*changed) {
            std::fprintf(stderr, "error: no user '%.*s'\n", static_cast<int>(args[1].size()),
                         args[1].data());
            return 1;
        }
        std::printf("%s is now %.*s (takes effect on their next request)\n", username.c_str(),
                    static_cast<int>(role.size()), role.data());
        return 0;
    }
    if (command == "set-password" && args.size() == 2) {
        const auto first = read_hidden("new password: ");
        if (!first) {
            std::fprintf(stderr, "error: set-password needs a terminal to type the password in\n");
            return 1;
        }
        const auto second = read_hidden("again: ");
        if (!second || *second != *first) {
            std::fprintf(stderr, "error: the passwords don't match; nothing changed\n");
            return 1;
        }
        auth::UserStore store(*db);
        auth::AuthService service(store);
        const auto user = service.reset_password(args[1], *first);
        if (!user) {
            std::fprintf(stderr, "error: %s\n", user.error().message.c_str());
            return 1;
        }
        std::printf("password set for %s; every session of theirs is signed out\n",
                    user->username.c_str());
        return 0;
    }
    return usage();
}
