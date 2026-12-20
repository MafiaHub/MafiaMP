#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace MafiaMP::Core {
    /**
     * Game files a server ships (the `gamefiles` lane, see shared/content/game_content_policy.h).
     *
     * Downloaded paks are unpacked under `<project>/cache/game_content/<pak hash>/` and the game's
     * file opens are answered from there, so the installed game stays untouched and every server
     * can bring its own map.
     *
     * The game reads some files once, at boot, long before a server is chosen. Every open is
     * therefore recorded together with what was served for it. When a server needs a file to be
     * something else than what the game has already read, the client restarts itself with that
     * server's content mounted from the start and connects again; when nothing read so far is
     * affected, the new content is mounted in place and the join goes on. The last server's content
     * stays mounted across launches, so a player returning to the same server never restarts.
     */
    class GameContent final {
      public:
        ~GameContent();
        struct Pak {
            std::string resource;
            std::string lane;
            std::string sha256;
            std::string path;
        };

        struct PendingConnect {
            std::string host;
            int port = 0;
        };

        enum class State { Idle, Working, Ready, RestartRequired, Failed };

        static GameContent &Get();

        /** Reads the saved mount and starts answering opens. Before the game opens anything. */
        void Init(const std::string &projectPath);

        /**
         * Answers one of the game's file opens. `open(path, context)` performs it: with the unpacked
         * file's path when mounted content carries the file, with nullptr for "the path the caller
         * asked for". The open is recorded once it succeeded, and the mount cannot change while it runs.
         * False when `path` is not game data: nothing was opened and the caller goes on as usual.
         */
        bool Open(const wchar_t *path, void *(*open)(const wchar_t *path, void *context), void *context, void *&handle);
        bool Open(const char *path, void *(*open)(const wchar_t *path, void *context), void *context, void *&handle);
        /** Only plain reads are answered from content; anything that could change or delete a file never is. */
        static bool IsPlainRead(unsigned long access, unsigned long disposition, unsigned long flags);

        /** Where a game-relative path is read from right now: the mounted copy or the installed one. */
        std::wstring EffectivePath(const std::string &gameRelative) const;

        /** Unpacks what the server announced (off the main thread) and works out how to apply it. */
        void Begin(std::vector<Pak> paks, const std::string &host, int port);
        /** Main thread. Ready applies the mount; RestartRequired has saved it for the next launch. */
        State Poll();
        /** The connection is gone: an unpack still running stops at the next step. */
        void Cancel();
        State GetState() const {
            return _state.load();
        }
        float GetProgress() const {
            const auto total = _bytesTotal.load();
            return total ? static_cast<float>(static_cast<double>(_bytesDone.load()) / static_cast<double>(total)) : 0.0f;
        }
        std::string GetError() const;

        /** Starts the launcher again, to connect to the saved server once this process is gone, and exits. */
        [[noreturn]] void Restart();

        /** A server to join right after boot: left by a restart, or given as `--connect host:port`. Once. */
        std::optional<PendingConnect> TakePendingConnect();

        size_t GetMountedCount() const;

      private:
        struct File {
            std::wstring path; // absolute, in the cache
            std::string tag;   // content identity: "<server it was unpacked for>|<crc32>:<size>"
        };
        struct Mounted {
            std::string sha256;
            std::string dir;
        };

        bool Normalize(const wchar_t *path, std::string &relative) const;
        void Work(std::vector<Pak> paks);
        bool Unpack(const Pak &pak, const std::string &dir, const std::string &origin, const std::unordered_map<std::string, File> &previous, std::string &error);
        static bool ReadIndex(const std::wstring &dir, std::unordered_map<std::string, File> &into);
        void LoadState();
        bool SaveState(const std::vector<Mounted> &mounted, const std::optional<PendingConnect> &connect, bool restart = false) const;
        void Prune(const std::vector<Mounted> &keep) const;

        std::wstring _root;     // <project>/cache/game_content
        std::wstring _project;
        std::wstring _gameRoot; // lower case, forward slashes, trailing slash

        mutable std::shared_mutex _mountMutex;
        std::unordered_map<std::string, File> _mount;
        std::vector<Mounted> _mounted;

        // game-relative path -> tag of what the game was given for it ("" = the installed file)
        std::mutex _openedMutex;
        std::unordered_map<std::string, std::string> _opened;

        std::optional<PendingConnect> _pendingConnect;
        // Pak hashes this launch was restarted to mount; a second restart for the same set would be a loop.
        std::optional<std::vector<std::string>> _restartedFor;

        std::thread _worker;
        std::atomic<State> _state {State::Idle};
        std::atomic<bool> _workerDone {false};
        std::atomic<bool> _cancel {false};
        std::atomic<uint64_t> _bytesDone {0};
        std::atomic<uint64_t> _bytesTotal {0};
        mutable std::mutex _resultMutex;
        std::string _error;
        std::unordered_map<std::string, File> _nextMount;
        std::vector<Mounted> _nextMounted;
        std::string _host;
        int _port = 0;
    };
} // namespace MafiaMP::Core
