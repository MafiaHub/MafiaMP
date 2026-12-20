#include "game_content.h"

#include "shared/content/game_content_policy.h"

#include <MinHook.h>
#include <Windows.h>
#include <shellapi.h>

#include <logging/logger.h>
#include <nlohmann/json.hpp>
#include <utils/hooking/hook_function.h>
#include <utils/streamed_assets/pak_archive.h>
#include <utils/string_utils.h>
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fmt/format.h>
#include <tuple>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace MafiaMP::Core {
    extern std::string gProjectPath;
}

namespace MafiaMP::Core {
    namespace {
        constexpr const char *kLog         = "GameContent";
        constexpr const wchar_t *kIndex    = L"index.json"; // written last: a folder with one is whole
        constexpr long long kConnectMaxAge = 15 * 60;       // seconds a saved "connect after restart" stays valid
        constexpr uint32_t kMaxDirectory   = 32u << 20;     // bytes of ZIP directory: 65535 entries fit many times over
        constexpr uint64_t kMaxUnpacked    = 16ull << 30;   // bytes one pak may unpack to
        constexpr uint64_t kDiskMargin     = 1ull << 30;    // bytes left free on the disk after an unpack

        auto Log() {
            return Framework::Logging::GetLogger(kLog);
        }

        std::wstring Wide(const std::string &text) {
            return Framework::Utils::StringUtils::NormalToWide(text);
        }
        std::string Narrow(const std::wstring &text) {
            return Framework::Utils::StringUtils::WideToNormal(text);
        }

        std::string Tag(uint32_t crc, uint64_t size) {
            char buffer[40];
            std::snprintf(buffer, sizeof(buffer), "%08x:%llu", crc, static_cast<unsigned long long>(size));
            return buffer;
        }

        bool EndsWithNoCase(const wchar_t *text, size_t length, const wchar_t *suffix) {
            const size_t n = std::wcslen(suffix);
            if (length < n) {
                return false;
            }
            for (size_t i = 0; i < n; ++i) {
                wchar_t c = text[length - n + i];
                if (c >= L'A' && c <= L'Z') {
                    c = static_cast<wchar_t>(c - L'A' + L'a');
                }
                if (c != suffix[i]) {
                    return false;
                }
            }
            return true;
        }

        uint16_t U16(const unsigned char *p) {
            return static_cast<uint16_t>(p[0] | (p[1] << 8));
        }
        uint32_t U32(const unsigned char *p) {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        }

        struct ZipEntry {
            std::string name;
            uint16_t method     = 0;
            uint32_t crc        = 0;
            uint32_t packed     = 0;
            uint32_t size       = 0;
            uint32_t headerAt   = 0;
        };

        // The central directory of a classic ZIP (the only kind a streamed pak is, see PakArchive).
        bool ReadDirectory(std::ifstream &in, uint64_t fileSize, std::vector<ZipEntry> &entries, std::string &error) {
            const uint64_t tailSize = std::min<uint64_t>(fileSize, 65557);
            std::vector<unsigned char> tail(static_cast<size_t>(tailSize));
            in.seekg(static_cast<std::streamoff>(fileSize - tailSize));
            in.read(reinterpret_cast<char *>(tail.data()), static_cast<std::streamsize>(tail.size()));
            if (!in || tail.size() < 22) {
                error = "pak is too short";
                return false;
            }
            size_t at = tail.size() - 22;
            for (;; --at) {
                if (U32(&tail[at]) == 0x06054b50) {
                    break;
                }
                if (at == 0) {
                    error = "pak has no directory";
                    return false;
                }
            }
            const uint16_t count    = U16(&tail[at + 10]);
            const uint32_t dirSize  = U32(&tail[at + 12]);
            const uint32_t dirStart = U32(&tail[at + 16]);
            if (static_cast<uint64_t>(dirStart) + dirSize > fileSize) {
                error = "pak directory is out of bounds";
                return false;
            }
            if (dirSize > kMaxDirectory) {
                error = "pak directory is too large";
                return false;
            }
            std::vector<unsigned char> dir(dirSize);
            in.seekg(dirStart);
            in.read(reinterpret_cast<char *>(dir.data()), dirSize);
            if (!in) {
                error = "pak directory could not be read";
                return false;
            }
            size_t p = 0;
            for (uint16_t i = 0; i < count; ++i) {
                if (p + 46 > dir.size() || U32(&dir[p]) != 0x02014b50) {
                    error = "pak directory is damaged";
                    return false;
                }
                ZipEntry e;
                e.method           = U16(&dir[p + 10]);
                e.crc              = U32(&dir[p + 16]);
                e.packed           = U32(&dir[p + 20]);
                e.size             = U32(&dir[p + 24]);
                const uint16_t n   = U16(&dir[p + 28]);
                const uint16_t x   = U16(&dir[p + 30]);
                const uint16_t c   = U16(&dir[p + 32]);
                e.headerAt         = U32(&dir[p + 42]);
                if (p + 46 + n > dir.size()) {
                    error = "pak directory is damaged";
                    return false;
                }
                e.name.assign(reinterpret_cast<const char *>(&dir[p + 46]), n);
                p += 46u + n + x + c;
                if (!e.name.empty() && e.name.back() != '/') {
                    entries.push_back(std::move(e));
                }
            }
            return true;
        }

        // Writes one entry to `target`; the bytes are checked against the directory's CRC and size.
        bool ExtractEntry(std::ifstream &in, uint64_t fileSize, const ZipEntry &e, const fs::path &target, std::atomic<uint64_t> &done, const std::atomic<bool> &cancel, std::string &error) {
            unsigned char header[30];
            in.clear();
            in.seekg(e.headerAt);
            in.read(reinterpret_cast<char *>(header), sizeof(header));
            if (!in || U32(header) != 0x04034b50) {
                error = "pak entry header is damaged: " + e.name;
                return false;
            }
            const uint64_t dataAt = static_cast<uint64_t>(e.headerAt) + 30 + U16(header + 26) + U16(header + 28);
            if (dataAt + e.packed > fileSize || (e.method != 0 && e.method != 8)) {
                error = "pak entry cannot be read: " + e.name;
                return false;
            }
            in.seekg(static_cast<std::streamoff>(dataAt));

            std::error_code ec;
            fs::create_directories(target.parent_path(), ec);
            if (fs::exists(target, ec)) {
                error = "pak carries a file twice: " + e.name; // two names for one file on disk
                return false;
            }
            std::ofstream out(target, std::ios::binary | std::ios::trunc);
            if (!out) {
                error = "cannot write " + e.name;
                return false;
            }
            // Checked at every block: a full disk or a dropped connection ends the entry at once.
            const auto stopped = [&]() {
                if (cancel.load()) {
                    error = "unpacking was cancelled";
                    return true;
                }
                if (!out) {
                    error = "cannot write " + e.name + " (disk full?)";
                    return true;
                }
                return false;
            };

            constexpr size_t kBuffer = 1 << 20;
            std::vector<unsigned char> input(kBuffer), output(kBuffer);
            uint32_t crc      = static_cast<uint32_t>(crc32(0L, Z_NULL, 0));
            uint64_t written  = 0;
            uint64_t remaining = e.packed;

            if (e.method == 0) {
                while (remaining > 0) {
                    const size_t n = static_cast<size_t>(std::min<uint64_t>(remaining, kBuffer));
                    in.read(reinterpret_cast<char *>(input.data()), static_cast<std::streamsize>(n));
                    if (!in) {
                        error = "pak ended inside " + e.name;
                        return false;
                    }
                    crc = static_cast<uint32_t>(crc32(crc, input.data(), static_cast<uInt>(n)));
                    out.write(reinterpret_cast<const char *>(input.data()), static_cast<std::streamsize>(n));
                    written += n;
                    remaining -= n;
                    done += n;
                    if (stopped()) {
                        return false;
                    }
                }
            }
            else {
                z_stream z {};
                if (inflateInit2(&z, -MAX_WBITS) != Z_OK) {
                    error = "inflate could not start";
                    return false;
                }
                int status = Z_OK;
                while (status != Z_STREAM_END) {
                    if (z.avail_in == 0 && remaining > 0) {
                        const size_t n = static_cast<size_t>(std::min<uint64_t>(remaining, kBuffer));
                        in.read(reinterpret_cast<char *>(input.data()), static_cast<std::streamsize>(n));
                        if (!in) {
                            inflateEnd(&z);
                            error = "pak ended inside " + e.name;
                            return false;
                        }
                        remaining -= n;
                        z.next_in  = input.data();
                        z.avail_in = static_cast<uInt>(n);
                    }
                    z.next_out  = output.data();
                    z.avail_out = static_cast<uInt>(kBuffer);
                    status      = inflate(&z, Z_NO_FLUSH);
                    if (status != Z_OK && status != Z_STREAM_END) {
                        inflateEnd(&z);
                        error = "pak entry is damaged: " + e.name;
                        return false;
                    }
                    const size_t n = kBuffer - z.avail_out;
                    if (n == 0 && status == Z_OK && z.avail_in == 0 && remaining == 0) {
                        inflateEnd(&z);
                        error = "pak entry is cut short: " + e.name;
                        return false;
                    }
                    written += n;
                    if (written > e.size) {
                        inflateEnd(&z);
                        error = "pak entry is larger than announced: " + e.name;
                        return false;
                    }
                    crc = static_cast<uint32_t>(crc32(crc, output.data(), static_cast<uInt>(n)));
                    out.write(reinterpret_cast<const char *>(output.data()), static_cast<std::streamsize>(n));
                    done += n;
                    if (stopped()) {
                        inflateEnd(&z);
                        return false;
                    }
                }
                inflateEnd(&z);
            }
            out.flush();
            out.close();
            if (!out || written != e.size || crc != e.crc) {
                error = "pak entry failed its check: " + e.name;
                fs::remove(target, ec);
                return false;
            }
            return true;
        }
    } // namespace

    GameContent::~GameContent() {
        _cancel.store(true);
        if (_worker.joinable()) {
            _worker.join();
        }
    }

    void GameContent::Cancel() {
        _cancel.store(true);
    }

    GameContent &GameContent::Get() {
        static GameContent instance;
        return instance;
    }

    void GameContent::Init(const std::string &projectPath) {
        _project = Wide(projectPath);
        _root    = _project + L"\\cache\\game_content";

        wchar_t cwd[1024] = {};
        const DWORD n     = GetCurrentDirectoryW(1024, cwd);
        _gameRoot.assign(cwd, n < 1024 ? n : 0);
        for (auto &c : _gameRoot) {
            if (c == L'\\') {
                c = L'/';
            }
            else if (c >= L'A' && c <= L'Z') {
                c = static_cast<wchar_t>(c - L'A' + L'a');
            }
        }
        if (!_gameRoot.empty() && _gameRoot.back() != L'/') {
            _gameRoot.push_back(L'/');
        }

        LoadState();

        // `--connect host:port` (or `--connect=host:port`) joins a server straight from the launcher's command line.
        int argc     = 0;
        LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            for (int i = 1; i < argc; ++i) {
                std::wstring arg = argv[i];
                std::wstring value;
                if (arg == L"--connect" && i + 1 < argc) {
                    value = argv[++i];
                }
                else if (arg.rfind(L"--connect=", 0) == 0) {
                    value = arg.substr(10);
                }
                const auto colon = value.rfind(L':');
                if (!value.empty() && colon != std::wstring::npos && colon > 0) {
                    const int port = _wtoi(value.substr(colon + 1).c_str());
                    if (port > 0 && port < 65536) {
                        _pendingConnect = PendingConnect {Narrow(value.substr(0, colon)), port};
                    }
                }
            }
            LocalFree(argv);
        }

        Log()->info("{} file(s) mounted from {} pak(s), game folder {}", _mount.size(), _mounted.size(), Narrow(_gameRoot));
    }

    bool GameContent::ReadIndex(const std::wstring &dir, std::unordered_map<std::string, File> &into) {
        std::ifstream in(fs::path(dir) / kIndex, std::ios::binary);
        if (!in) {
            return false;
        }
        const auto index = nlohmann::json::parse(in, nullptr, false);
        if (!index.is_object() || !index.contains("files") || !index["files"].is_object()) {
            return false;
        }
        // Which server the folder was unpacked for is part of every file's identity: a file is only
        // ever taken for "the same" as another one this server itself shipped. CRC and size alone can
        // be made to match by anyone.
        const std::string origin = index.contains("origin") && index["origin"].is_string() ? index["origin"].get<std::string>() : std::string();
        for (const auto &[name, tag] : index["files"].items()) {
            if (!tag.is_string() || !Shared::Content::GameContentPolicy::IsMountable(name)) {
                continue;
            }
            std::wstring file = dir + L"\\" + Wide(name);
            std::replace(file.begin(), file.end(), L'/', L'\\');
            const std::string text = tag.get<std::string>();
            const auto colon       = text.find(':');
            std::error_code ec;
            // A folder that lost a file, or holds one cut short by a crash, is not whole.
            if (colon == std::string::npos || !fs::is_regular_file(fs::path(file), ec) || std::to_string(fs::file_size(fs::path(file), ec)) != text.substr(colon + 1) || ec) {
                return false;
            }
            into[name] = File {std::move(file), origin + "|" + text};
        }
        return true;
    }

    void GameContent::LoadState() {
        nlohmann::json state;
        {
            // Closed before anything is saved: an open file cannot be replaced.
            std::ifstream in(fs::path(_root) / L"state.json", std::ios::binary);
            if (!in) {
                return;
            }
            state = nlohmann::json::parse(in, nullptr, false);
        }
        if (!state.is_object()) {
            return;
        }
        if (state.contains("mounted") && state["mounted"].is_array()) {
            std::unordered_map<std::string, File> mount;
            std::vector<Mounted> mounted;
            bool whole = true;
            for (const auto &item : state["mounted"]) {
                if (!item.is_object() || !item.contains("sha256") || !item.contains("dir") || !item["sha256"].is_string() || !item["dir"].is_string()) {
                    continue;
                }
                const std::string dir = item["dir"];
                if (dir.empty() || dir.find_first_not_of("0123456789abcdef") != std::string::npos) {
                    continue;
                }
                if (!ReadIndex(_root + L"\\" + Wide(dir), mount)) {
                    whole = false;
                    break;
                }
                mounted.push_back({item["sha256"], dir});
            }
            // A set with a pak missing is not what any server asked for: boot on the installed game and
            // let the next connect unpack it again.
            if (whole) {
                _mount   = std::move(mount);
                _mounted = std::move(mounted);
            }
        }
        if (state.contains("connect") && state["connect"].is_object()) {
            const auto &c = state["connect"];
            if (c.contains("host") && c["host"].is_string() && c.contains("port") && c["port"].is_number_integer() && c.contains("time") && c["time"].is_number_integer()) {
                const long long age = static_cast<long long>(std::time(nullptr)) - c["time"].get<long long>();
                if (age >= 0 && age < kConnectMaxAge) {
                    _pendingConnect = PendingConnect {c["host"], c["port"]};
                    if (state.contains("restart") && state["restart"].is_array()) {
                        std::vector<std::string> target;
                        for (const auto &hash : state["restart"]) {
                            if (hash.is_string()) {
                                target.push_back(hash.get<std::string>());
                            }
                        }
                        _restartedFor = std::move(target);
                    }
                }
            }
            // One launch, one try: the request is consumed whether or not it is still fresh.
            SaveState(_mounted, std::nullopt);
        }
    }

    bool GameContent::SaveState(const std::vector<Mounted> &mounted, const std::optional<PendingConnect> &connect, bool restart) const {
        nlohmann::json state;
        state["mounted"] = nlohmann::json::array();
        for (const auto &m : mounted) {
            state["mounted"].push_back({{"sha256", m.sha256}, {"dir", m.dir}});
        }
        if (connect) {
            state["connect"] = {{"host", connect->host}, {"port", connect->port}, {"time", static_cast<long long>(std::time(nullptr))}};
        }
        if (restart) {
            state["restart"] = nlohmann::json::array();
            for (const auto &m : mounted) {
                state["restart"].push_back(m.sha256);
            }
        }
        std::error_code ec;
        fs::create_directories(fs::path(_root), ec);
        const fs::path target = fs::path(_root) / L"state.json";
        const fs::path temp   = fs::path(_root) / L"state.json.tmp";
        bool written          = false;
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out << state.dump(2);
            out.flush();
            written = static_cast<bool>(out);
        }
        // Only a file that was written whole may replace the good one.
        if (!written || !MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            Log()->error("content state could not be saved ({})", written ? GetLastError() : 0);
            fs::remove(temp, ec);
            return false;
        }
        return true;
    }

    bool GameContent::Normalize(const wchar_t *path, std::string &relative) const {
        const size_t length = std::wcslen(path);
        if (length < 5 || length > 600) {
            return false;
        }
        // Everything the game opens passes here: leave at the first test for all but game data.
        if (!EndsWithNoCase(path, length, L".sds") && !EndsWithNoCase(path, length, L".mtl")) {
            return false;
        }
        std::wstring text;
        text.reserve(length);
        size_t start = 0;
        if (length > 4 && path[0] == L'\\' && path[1] == L'\\' && path[2] == L'?' && path[3] == L'\\') {
            start = 4;
        }
        for (size_t i = start; i < length; ++i) {
            wchar_t c = path[i];
            if (c == L'\\') {
                c = L'/';
            }
            else if (c >= L'A' && c <= L'Z') {
                c = static_cast<wchar_t>(c - L'A' + L'a');
            }
            if (c == L'/' && !text.empty() && text.back() == L'/') {
                continue;
            }
            text.push_back(c);
        }
        size_t from = 0;
        if (!_gameRoot.empty() && text.size() > _gameRoot.size() && text.compare(0, _gameRoot.size(), _gameRoot) == 0) {
            from = _gameRoot.size();
        }
        else if (text.find(L':') != std::wstring::npos || text.front() == L'/') {
            return false; // absolute, and not inside the game
        }
        while (text.compare(from, 2, L"./") == 0) {
            from += 2;
        }
        relative.clear();
        relative.reserve(text.size() - from);
        for (size_t i = from; i < text.size(); ++i) {
            if (text[i] > 127) {
                return false;
            }
            relative.push_back(static_cast<char>(text[i]));
        }
        return Shared::Content::GameContentPolicy::IsMountable(relative);
    }

    bool GameContent::IsPlainRead(unsigned long access, unsigned long disposition, unsigned long flags) {
        constexpr unsigned long kRead = GENERIC_READ | FILE_GENERIC_READ | SYNCHRONIZE | READ_CONTROL;
        return disposition == OPEN_EXISTING && (access & ~kRead) == 0 && (flags & FILE_FLAG_DELETE_ON_CLOSE) == 0;
    }

    bool GameContent::Open(const wchar_t *path, void *(*open)(const wchar_t *path, void *context), void *context, void *&handle) {
        static thread_local bool inside = false; // logging and the open itself may open files too
        if (inside || !path || _root.empty()) {
            return false;
        }
        std::string relative;
        if (!Normalize(path, relative)) {
            return false;
        }
        inside       = true;
        bool served  = false;
        bool first   = false;
        DWORD status = ERROR_SUCCESS;
        {
            // Held across the open: the mount is not swapped, and its folders not removed, under a
            // file that is being opened. Lock order is always mount, then opened.
            std::shared_lock lock(_mountMutex);
            std::string tag;
            handle = INVALID_HANDLE_VALUE;
            if (const auto it = _mount.find(relative); it != _mount.end()) {
                handle = open(it->second.path.c_str(), context);
                if (handle != INVALID_HANDLE_VALUE) {
                    tag    = it->second.tag;
                    served = true;
                }
                else if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) {
                    status = GetLastError(); // a real refusal (sharing, access): the caller gets it as it is
                }
            }
            if (handle == INVALID_HANDLE_VALUE && status == ERROR_SUCCESS) {
                // Not mounted, or the unpacked copy is gone: the installed file.
                handle = open(nullptr, context);
                status = GetLastError();
            }
            if (handle != INVALID_HANDLE_VALUE) {
                // Only what was really opened counts as read.
                std::lock_guard opened(_openedMutex);
                const auto [it, inserted] = _opened.try_emplace(relative, tag);
                first                     = inserted;
                if (!inserted && it->second != tag) {
                    it->second = tag; // read again after a mount changed in place
                    first      = true;
                }
            }
        }
        if (first) {
            Log()->debug("open {} <- {}", relative, served ? "server content" : "installed game");
        }
        SetLastError(status);
        inside = false;
        return true;
    }

    bool GameContent::Open(const char *path, void *(*open)(const wchar_t *path, void *context), void *context, void *&handle) {
        if (!path || _root.empty()) {
            return false;
        }
        const size_t length = std::strlen(path);
        if (length < 5 || length > 600 || (_stricmp(path + length - 4, ".sds") != 0 && _stricmp(path + length - 4, ".mtl") != 0)) {
            return false;
        }
        std::wstring wide(length, L'\0');
        const int n = MultiByteToWideChar(CP_ACP, 0, path, static_cast<int>(length), wide.data(), static_cast<int>(length));
        if (n <= 0) {
            return false;
        }
        wide.resize(static_cast<size_t>(n));
        return Open(wide.c_str(), open, context, handle);
    }

    std::wstring GameContent::EffectivePath(const std::string &gameRelative) const {
        std::shared_lock lock(_mountMutex);
        if (const auto it = _mount.find(gameRelative); it != _mount.end()) {
            return it->second.path;
        }
        return Wide(gameRelative);
    }

    size_t GameContent::GetMountedCount() const {
        std::shared_lock lock(_mountMutex);
        return _mount.size();
    }

    std::string GameContent::GetError() const {
        std::lock_guard lock(_resultMutex);
        return _error;
    }

    std::optional<GameContent::PendingConnect> GameContent::TakePendingConnect() {
        auto pending = _pendingConnect;
        _pendingConnect.reset();
        return pending;
    }

    void GameContent::Begin(std::vector<Pak> paks, const std::string &host, int port) {
        // An unpack left over from a connection that dropped stops at its next block.
        _cancel.store(true);
        if (_worker.joinable()) {
            _worker.join();
        }
        _cancel.store(false);
        _host = host;
        _port = port;
        _bytesDone.store(0);
        _bytesTotal.store(0);
        _workerDone.store(false);
        {
            std::lock_guard lock(_resultMutex);
            _error.clear();
            _nextMount.clear();
            _nextMounted.clear();
        }
        _state.store(State::Working);
        _worker = std::thread([this, paks = std::move(paks)]() mutable {
            try {
                Work(std::move(paks));
            }
            catch (const std::exception &e) {
                std::lock_guard lock(_resultMutex);
                _error = std::string("server content could not be unpacked: ") + e.what();
                _workerDone.store(true);
            }
            catch (...) {
                std::lock_guard lock(_resultMutex);
                _error = "server content could not be unpacked";
                _workerDone.store(true);
            }
        });
    }

    void GameContent::Work(std::vector<Pak> paks) {
        std::unordered_map<std::string, File> previous;
        {
            std::shared_lock lock(_mountMutex);
            previous = _mount;
        }
        // Announcement order decides nothing: a file two paks carry goes to the later resource and lane
        // name, the same on every client and whatever the paks' hashes are.
        std::sort(paks.begin(), paks.end(), [](const Pak &a, const Pak &b) {
            return std::tie(a.resource, a.lane, a.sha256) < std::tie(b.resource, b.lane, b.sha256);
        });
        const std::string origin = _host + ":" + std::to_string(_port);

        uint64_t total = 0;
        for (const auto &pak : paks) {
            std::error_code ec;
            total += fs::file_size(fs::path(Wide(pak.path)), ec);
        }
        _bytesTotal.store(total ? total * 2 : 1); // roughly: packed bytes read, unpacked bytes written

        std::unordered_map<std::string, File> mount;
        std::vector<Mounted> mounted;
        std::string error;
        for (const auto &pak : paks) {
            const std::string dir = pak.sha256.substr(0, 16);
            if (dir.size() != 16 || dir.find_first_not_of("0123456789abcdef") != std::string::npos) {
                error = "pak has no usable hash";
                break;
            }
            const std::wstring folder = _root + L"\\" + Wide(dir);
            std::unordered_map<std::string, File> files;
            if (!ReadIndex(folder, files)) {
                if (!Unpack(pak, dir, origin, previous, error)) {
                    std::error_code ec;
                    fs::remove_all(fs::path(folder), ec); // nothing half-unpacked stays on the disk
                    break;
                }
                files.clear();
                if (!ReadIndex(folder, files)) {
                    error = "unpacked content could not be read back";
                    break;
                }
            }
            for (auto &[name, file] : files) {
                mount[name] = std::move(file);
            }
            mounted.push_back({pak.sha256, dir});
        }

        {
            std::lock_guard lock(_resultMutex);
            _error       = error;
            _nextMount   = std::move(mount);
            _nextMounted = std::move(mounted);
        }
        _workerDone.store(true);
    }

    bool GameContent::Unpack(const Pak &pak, const std::string &dir, const std::string &origin, const std::unordered_map<std::string, File> &previous, std::string &error) {
        const Shared::Content::GameContentPolicy policy;
        std::vector<Framework::Utils::StreamedAssets::PakEntry> validated;
        if (!Framework::Utils::StreamedAssets::PakArchive::Validate(pak.path, policy, pak.lane, pak.resource, validated, error)) {
            error = "server content was refused: " + error;
            return false;
        }

        const fs::path source(Wide(pak.path));
        std::error_code ec;
        const uint64_t fileSize = fs::file_size(source, ec);
        std::ifstream in(source, std::ios::binary);
        if (ec || !in) {
            error = "pak cannot be opened";
            return false;
        }
        std::vector<ZipEntry> entries;
        if (!ReadDirectory(in, fileSize, entries, error)) {
            return false;
        }

        // The server is not trusted: what the pak claims to unpack to must be sane and must fit, and no
        // two entries may share their bytes (a small pak that unpacks to terabytes).
        uint64_t unpacked = 0;
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
        ranges.reserve(entries.size());
        for (const auto &e : entries) {
            unpacked += e.size;
            ranges.emplace_back(e.headerAt, static_cast<uint64_t>(e.headerAt) + 30 + e.packed);
        }
        std::sort(ranges.begin(), ranges.end());
        for (size_t i = 1; i < ranges.size(); ++i) {
            if (ranges[i].first < ranges[i - 1].second) {
                error = "server content was refused: entries overlap";
                return false;
            }
        }
        const fs::path folder = fs::path(_root) / Wide(dir);
        fs::remove_all(folder, ec); // whatever a cut-short unpack left
        fs::create_directories(folder, ec);
        ULARGE_INTEGER freeBytes {};
        if (unpacked > kMaxUnpacked || (GetDiskFreeSpaceExW(folder.c_str(), &freeBytes, nullptr, nullptr) && unpacked + kDiskMargin > freeBytes.QuadPart)) {
            error = fmt::format("not enough disk space for this server's content ({} MB needed)", (unpacked + kDiskMargin) >> 20);
            return false;
        }

        const auto started = std::chrono::steady_clock::now();
        uint64_t linked    = 0;
        nlohmann::json files = nlohmann::json::object();
        for (const auto &e : entries) {
            std::string name, reason;
            if (!policy.NormalizeEntry(pak.lane, pak.resource, e.name, name, reason) || name != e.name) {
                error = "server content was refused: " + e.name;
                return false;
            }
            if (_cancel.load()) {
                error = "unpacking was cancelled";
                return false;
            }
            const std::string tag = Tag(e.crc, e.size);
            const fs::path target = folder / Wide(name);
            fs::create_directories(target.parent_path(), ec);

            // A file the previous content already holds byte for byte is linked, not unpacked again: an
            // update that touches one district costs that district.
            bool have = false;
            if (const auto it = previous.find(name); it != previous.end() && it->second.tag == origin + "|" + tag) {
                have = CreateHardLinkW(target.c_str(), it->second.path.c_str(), nullptr) != FALSE;
                if (have) {
                    linked += e.size;
                    _bytesDone += static_cast<uint64_t>(e.packed) + e.size;
                }
            }
            if (!have) {
                const uint64_t before = _bytesDone.load();
                if (!ExtractEntry(in, fileSize, e, target, _bytesDone, _cancel, error)) {
                    return false;
                }
                _bytesDone.store(before + e.packed + e.size);
            }
            files[name] = tag;
        }

        nlohmann::json index;
        index["sha256"] = pak.sha256;
        index["origin"] = origin;
        index["files"]  = std::move(files);
        {
            std::ofstream out(folder / kIndex, std::ios::binary | std::ios::trunc);
            out << index.dump();
            out.flush();
            if (!out) {
                error = "content index could not be written";
                return false;
            }
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        Log()->info("unpacked {} ({} files, {} MB reused) in {} ms", source.filename().string(), entries.size(), linked >> 20, ms);
        return true;
    }

    GameContent::State GameContent::Poll() {
        if (_state.load() != State::Working || !_workerDone.load()) {
            return _state.load();
        }
        if (_worker.joinable()) {
            _worker.join();
        }

        std::unordered_map<std::string, File> next;
        std::vector<Mounted> mounted;
        {
            std::lock_guard lock(_resultMutex);
            if (!_error.empty()) {
                Log()->error("{}", _error);
                _state.store(State::Failed);
                return State::Failed;
            }
            next    = std::move(_nextMount);
            mounted = std::move(_nextMounted);
        }

        std::vector<std::string> targetHashes;
        for (const auto &m : mounted) {
            targetHashes.push_back(m.sha256);
        }
        const std::string server = _host + ":" + std::to_string(_port);

        // What the game has already read must be what this server wants it to have read. Checked and
        // applied under one lock, so no open slips in between (lock order: mount, then opened).
        std::vector<std::string> stale;
        {
            std::unique_lock lock(_mountMutex);
            {
                std::lock_guard opened(_openedMutex);
                for (const auto &[name, tag] : _opened) {
                    const auto it          = next.find(name);
                    const std::string want = it != next.end() ? it->second.tag : std::string();
                    if (want != tag) {
                        stale.push_back(name);
                    }
                }
            }
            if (stale.empty()) {
                _mount   = std::move(next);
                _mounted = mounted;
            }
        }

        if (!stale.empty()) {
            std::sort(stale.begin(), stale.end());
            Log()->info("{} file(s) the game already read differ on {} (first: {})", stale.size(), server, stale.front());
            if (_restartedFor && *_restartedFor == targetHashes) {
                // This launch is itself the restart for exactly this content and the game still read
                // something else: another restart would change nothing, so do not loop.
                std::lock_guard lock(_resultMutex);
                _error = "The game could not be restarted with this server's content.";
                _state.store(State::Failed);
                return State::Failed;
            }
            if (!SaveState(mounted, PendingConnect {_host, _port}, true)) {
                // Restarting without the saved state would boot as before and ask for a restart again.
                std::lock_guard lock(_resultMutex);
                _error = "This server's content could not be saved (disk full?).";
                _state.store(State::Failed);
                return State::Failed;
            }
            _state.store(State::RestartRequired);
            return State::RestartRequired;
        }

        _restartedFor.reset(); // the mount moved on in place; a later restart is a new decision
        SaveState(mounted, std::nullopt);
        Prune(mounted);
        Log()->info("{} file(s) mounted for {} without a restart", GetMountedCount(), server);
        _state.store(State::Ready);
        return State::Ready;
    }

    // Unpacked folders nothing mounts any more. Files the game still holds open stay until the next prune.
    void GameContent::Prune(const std::vector<Mounted> &keep) const {
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator(fs::path(_root), ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            const std::wstring name = entry.path().filename().wstring();
            if (std::none_of(keep.begin(), keep.end(), [&](const Mounted &m) {
                    return Wide(m.dir) == name;
                })) {
                fs::remove_all(entry.path(), ec);
            }
        }
    }

    void GameContent::Restart() {
        const std::wstring launcher = _project + L"\\MafiaMPLauncher.exe";
        std::wstring command        = L"\"" + launcher + L"\" --wait-pid=" + std::to_wstring(GetCurrentProcessId());
        STARTUPINFOW si {};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi {};
        Log()->info("restarting to mount server content");
        Log()->flush();
        if (CreateProcessW(launcher.c_str(), command.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, _project.c_str(), &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        else {
            Log()->error("launcher could not be started ({})", GetLastError());
            Log()->flush();
        }
        TerminateProcess(GetCurrentProcess(), 0);
        for (;;) {
            Sleep(1000);
        }
    }
} // namespace MafiaMP::Core

namespace {
    typedef HANDLE(WINAPI *CreateFileW_t)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
    CreateFileW_t CreateFileW__Original = nullptr;

    struct OpenArgs {
        LPCWSTR name;
        DWORD access, share;
        LPSECURITY_ATTRIBUTES security;
        DWORD disposition, flags;
        HANDLE templateFile;
    };

    HANDLE WINAPI CreateFileW__Hook(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security, DWORD disposition, DWORD flags, HANDLE templateFile) {
        if (MafiaMP::Core::GameContent::IsPlainRead(access, disposition, flags)) {
            OpenArgs args {name, access, share, security, disposition, flags, templateFile};
            void *handle = nullptr;
            const auto open = [](const wchar_t *path, void *context) -> void * {
                const auto &a = *static_cast<OpenArgs *>(context);
                return CreateFileW__Original(path ? path : a.name, a.access, a.share, a.security, a.disposition, a.flags, a.templateFile);
            };
            if (MafiaMP::Core::GameContent::Get().Open(name, open, &args, handle)) {
                return handle;
            }
        }
        return CreateFileW__Original(name, access, share, security, disposition, flags, templateFile);
    }
} // namespace

static InitFunction init([]() {
    MafiaMP::Core::GameContent::Get().Init(MafiaMP::Core::gProjectPath);
    MH_CreateHook((LPVOID)&CreateFileW, (PBYTE)&CreateFileW__Hook, reinterpret_cast<void **>(&CreateFileW__Original));
    },
    "GameContent");
