// SPDX-License-Identifier: GPL-2.0-or-later
// Internal CPU tool. The Python entry point verifies source/binary identity.
#include "video_core/order_level_recipe_seed.h"
#include "video_core/order_level_recipes.h"
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <io.h>
#include <sys/locking.h>
#else
#include <sys/file.h>
#include <unistd.h>
#endif

namespace {
class StateLock {
    FILE *file{};

  public:
    explicit StateLock(const std::filesystem::path &state) {
        if (!Storage::LevelRecipes::SafePath(state) || !std::filesystem::is_directory(state))
            throw std::runtime_error("state absent/redirected");
        const auto path = state / "session.lock";
        if (!Storage::LevelRecipes::SafePath(path))
            throw std::runtime_error("redirected session lock");
#ifdef _WIN32
        file = _wfopen(path.c_str(), L"a+b");
#else
        file = std::fopen(path.c_str(), "a+b");
#endif
        if (!file)
            throw std::runtime_error("cannot open state session lock");
        bool locked = false;
#ifdef _WIN32
        std::rewind(file);
        if (std::fgetc(file) == EOF && !std::ferror(file)) {
            std::fputc('0', file);
            std::fflush(file);
        }
        std::rewind(file);
        locked = !std::ferror(file) && _locking(_fileno(file), _LK_NBLCK, 1) == 0;
#else
        locked = flock(fileno(file), LOCK_EX | LOCK_NB) == 0;
#endif
        if (!locked) {
            std::fclose(file);
            file = nullptr;
            throw std::runtime_error("state is running/being prepared; exit it before seeding");
        }
    }
    ~StateLock() {
        if (file)
            std::fclose(file);
    }
    StateLock(const StateLock &) = delete;
    StateLock &operator=(const StateLock &) = delete;
};
} // namespace

int main(int argc, char **argv) {
    try {
        std::map<std::string, std::string> args;
        std::vector<std::filesystem::path> visits;
        bool apply = false;
        for (int i = 1; i < argc; ++i) {
            const std::string key = argv[i];
            if (key == "--apply") {
                if (apply)
                    throw std::runtime_error("duplicate --apply");
                apply = true;
                continue;
            }
            if (key == "--visit-state") {
                if (++i == argc)
                    throw std::runtime_error("missing visit state");
                visits.push_back(std::filesystem::u8path(argv[i]));
                continue;
            }
            if (key != "--merge-level" && key != "--source-state" && key != "--player-state" &&
                key != "--abi" && key != "--feature" && key != "--compatibility")
                throw std::runtime_error("unknown argument");
            if (++i == argc || !args.emplace(key, argv[i]).second)
                throw std::runtime_error("missing/duplicate argument");
        }
        if (args.size() != 5 + args.count("--merge-level"))
            throw std::runtime_error(
                "source/player state, ABI, feature and compatibility are required");
        Storage::RecipeSeedRequest request{
            .source_state = std::filesystem::u8path(args.at("--source-state")),
            .player_state = std::filesystem::u8path(args.at("--player-state")),
            .abi = args.at("--abi"),
            .feature = args.at("--feature"),
            .compatibility = args.at("--compatibility"),
            .apply = apply};
        if (args.contains("--merge-level")) {
            request.merge_level = args.at("--merge-level");
            if (request.merge_level.empty())
                throw std::runtime_error("empty merge level");
        }
        if (!visits.empty() && request.merge_level.empty())
            throw std::runtime_error("--visit-state requires --merge-level");
        request.visits = std::move(visits);
        // Both normal CLI and benchmark processes hold this exact state lock.
        // Nonblocking: never seed an active source or player and never stop it.
        StateLock source_lock{request.source_state};
        StateLock player_lock{request.player_state};
        std::vector<std::unique_ptr<StateLock>> locks;
        for (const auto &state : request.visits)
            locks.emplace_back(std::make_unique<StateLock>(state));
        const auto result = Storage::SeedLevelRecipes(request);
        std::printf("{\"schema\":\"order-level-recipe-seed-v1\",\"applied\":%s,\"levels\":%zu,"
                    "\"keys\":%zu,\"referenced_blobs\":%zu,\"copied_blobs\":%zu,\"equivalent_meta_"
                    "blobs\":%zu,\"equivalent_key_blobs\":%zu,\"existing_keys\":%zu,"
                    "\"added_keys\":%zu,\"GPU_execution\":false}\n",
                    result.applied ? "true" : "false", result.levels, result.keys, result.blobs,
                    result.copied_blobs, result.equivalent_meta_blobs, result.equivalent_key_blobs,
                    result.existing_keys, result.added_keys);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "Recipe seed refused: %s\n", error.what());
        return 1;
    }
}
