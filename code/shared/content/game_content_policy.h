#pragma once

#include <utils/streamed_assets/policy.h>

#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace MafiaMP::Shared::Content {
    /**
     * What a server may ship for the game itself: a resource folder `gamefiles/` that mirrors the
     * game directory (`gamefiles/sds_retail/city/lh_02_little_italy_collisions.sds`). The server
     * packs it into an asset pak, the client downloads it on connect, unpacks it into its own cache
     * and serves those files to the game in place of the installed ones. The installed game is never
     * written to.
     *
     * The server is the threat model: only data formats under the game's data folders are accepted,
     * never anything executable, and never a path that leaves those folders.
     */
    class GameContentPolicy final: public Framework::Utils::StreamedAssets::Policy {
      public:
        static constexpr const char *kLane = "gamefiles";
        // A lane travels as one pak, and a pak is downloaded whole when anything in it changes. So a
        // server may spread its files over `gamefiles` and `gamefiles-01` .. `gamefiles-07`, each
        // mirroring the game directory the same way: an update then costs one small pak, not all of them.
        static constexpr int kExtraLanes = 7; // the framework announces at most 8 paks per resource

        const std::vector<std::string> &GetLanes() const override {
            static const std::vector<std::string> lanes = [] {
                std::vector<std::string> all {kLane};
                for (int i = 1; i <= kExtraLanes; ++i) {
                    all.push_back(std::string(kLane) + "-" + static_cast<char>('0' + i / 10) + static_cast<char>('0' + i % 10));
                }
                return all;
            }();
            return lanes;
        }

        /** Whether a lane carries game files (any of the lanes above). */
        static bool IsGameLane(std::string_view lane) {
            const std::string_view base {kLane};
            if (lane == base) {
                return true;
            }
            if (lane.size() != base.size() + 3 || lane.substr(0, base.size()) != base || lane[base.size()] != '-') {
                return false;
            }
            const char tens = lane[base.size() + 1], ones = lane[base.size() + 2];
            if (tens < '0' || tens > '9' || ones < '0' || ones > '9') {
                return false;
            }
            const int n = (tens - '0') * 10 + (ones - '0');
            return n >= 1 && n <= kExtraLanes;
        }

        bool NormalizeEntry(std::string_view lane, std::string_view /*resource*/, std::string_view raw, std::string &out, std::string &reason) const override {
            if (!IsGameLane(lane)) {
                reason = "unknown lane";
                return false;
            }
            std::string path;
            path.reserve(raw.size());
            for (const char c : raw) {
                if (c == '\\' || c == '/') {
                    if (path.empty() || path.back() == '/') {
                        continue; // leading or doubled separator
                    }
                    path.push_back('/');
                }
                else if (c >= 'A' && c <= 'Z') {
                    path.push_back(static_cast<char>(c - 'A' + 'a'));
                }
                else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
                    path.push_back(c);
                }
                else {
                    reason = "character not allowed in a game file path";
                    return false;
                }
            }
            if (path.empty() || path.size() > 200 || path.back() == '/') {
                reason = "empty or too long path";
                return false;
            }
            if (path.find("..") != std::string::npos || path.front() == '.' || path.find("/.") != std::string::npos) {
                reason = "path must stay inside the game folder";
                return false;
            }
            // Windows drops a trailing dot or space and answers device names in any folder: two entries
            // must never land on one file, and none on a device.
            size_t begin = 0;
            while (begin <= path.size()) {
                size_t end = path.find('/', begin);
                if (end == std::string::npos) {
                    end = path.size();
                }
                const std::string_view part = std::string_view(path).substr(begin, end - begin);
                const std::string_view stem = part.substr(0, part.find('.'));
                const bool device = stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" || (stem.size() == 4 && (stem.substr(0, 3) == "com" || stem.substr(0, 3) == "lpt") && stem[3] >= '0' && stem[3] <= '9');
                if (part.empty() || part.back() == '.' || device) {
                    reason = "path part is not a plain file or folder name";
                    return false;
                }
                begin = end + 1;
            }
            if (!IsMountable(path)) {
                reason = "only .sds under sds_retail/ and .mtl under edit/materials/ can be shipped";
                return false;
            }
            out = std::move(path);
            return true;
        }

        // Game archives the modding tools write are not compressed; deflate roughly halves them.
        bool PrefersStore(std::string_view /*normalized*/) const override {
            return false;
        }

        /** Whether a normalised game-relative path is one the client is willing to serve from a pak. */
        static bool IsMountable(std::string_view path) {
            const auto under = [&](std::string_view root, std::string_view ext) {
                return path.size() > root.size() + ext.size() && path.substr(0, root.size()) == root && path.substr(path.size() - ext.size()) == ext;
            };
            return under("sds_retail/", ".sds") || under("edit/materials/", ".mtl");
        }
    };
} // namespace MafiaMP::Shared::Content
