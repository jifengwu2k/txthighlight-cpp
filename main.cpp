// txthighlight - annotate local or remote UTF-8 text files and raster images
// in the browser.
//
// Inlined markup lives in assets/ and header-only dependencies live in vendor/.
// Raster formats use the system image libraries, and remote paths use libssh.

#include <cctype>
#include <cerrno>
#include <cmath>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <filesystem>
#include <format>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <gif_lib.h>
#include <jpeglib.h>
#include <libssh/libssh.h>
#include <libssh/sftp.h>
#include <png.h>
#include <webp/decode.h>

#include "CLI11.hpp"
#include "httplib.h"
#include "json.hpp"
#include "utf8cpp/utf8.h"
#include "uuid.h"

#include "assets/api_docs.hpp"
#include "assets/comments_section.hpp"
#include "assets/directory_page.hpp"
#include "assets/error_page.hpp"
#include "assets/image_page.hpp"
#include "assets/text_page.hpp"

namespace fs = std::filesystem;
namespace assets = txthighlight::assets;
using json = nlohmann::ordered_json;

namespace {

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

constexpr int http_ok = 200;
constexpr int http_created = 201;
constexpr int http_see_other = 303;
constexpr int http_bad_request = 400;
constexpr int http_not_found = 404;
constexpr int http_method_not_allowed = 405;
constexpr int http_conflict = 409;
constexpr int http_unsupported_media_type = 415;
constexpr int http_range_not_satisfiable = 416;
constexpr int http_internal_server_error = 500;

constexpr const char *server_version = "TextHighlighter/1.2";

constexpr std::string_view text_route = "/api/text";
constexpr std::string_view text_annotations_route = "/api/annotations/text";
constexpr std::string_view image_annotations_route = "/api/annotations/image";
constexpr std::string_view comments_route = "/api/comments";
constexpr std::string_view annotate_route = "/annotate";

// Downloads are streamed through a provider in 4 MiB buffers while keeping up
// to 32 asynchronous SFTP read requests (at most 64 KiB each) in flight.
constexpr std::size_t download_chunk_bytes = 4 * 1024 * 1024;
constexpr std::size_t sftp_read_chunk_bytes = 64 * 1024;
constexpr std::size_t sftp_pipeline_depth = 32;

// Annotation documents are small. The server accepts uploads of any size, so
// this limit is enforced only for the JSON request bodies of the annotation
// API.
constexpr std::size_t max_json_body_bytes = 8 * 1024 * 1024;

// Pending uploads and sidecars are hidden until their atomic rename.
constexpr std::string_view temporary_file_prefix = ".txthighlight-upload-";

// ---------------------------------------------------------------------------
// Errors
//
// One hierarchy, and each error already knows the status code it maps onto, so
// a request handler needs a single catch clause rather than a list of types.
// ---------------------------------------------------------------------------

class HttpError : public std::runtime_error {
public:
    HttpError(int status, std::string message)
        : std::runtime_error(std::move(message)), status_(status) {}

    [[nodiscard]] int status() const noexcept { return status_; }

private:
    int status_;
};

struct RequestNotFoundError : HttpError {
    explicit RequestNotFoundError(std::string message)
        : HttpError(http_not_found, std::move(message)) {}
};

struct BadRequestError : HttpError {
    explicit BadRequestError(std::string message)
        : HttpError(http_bad_request, std::move(message)) {}
};

// A file that exists but is neither UTF-8 text nor a supported raster image.
struct UnsupportedFileError : BadRequestError {
    using BadRequestError::BadRequestError;
};

// ---------------------------------------------------------------------------
// Text helpers
// ---------------------------------------------------------------------------

std::string html_escape(std::string_view input) {
    std::string escaped;
    escaped.reserve(input.size());
    for (const char character : input) {
        switch (character) {
        case '&':
            escaped += "&amp;";
            break;
        case '<':
            escaped += "&lt;";
            break;
        case '>':
            escaped += "&gt;";
            break;
        case '"':
            escaped += "&quot;";
            break;
        case '\'':
            escaped += "&#x27;";
            break;
        default:
            escaped.push_back(character);
            break;
        }
    }
    return escaped;
}

std::optional<unsigned> hex_value(char character) {
    if (character >= '0' && character <= '9')
        return static_cast<unsigned>(character - '0');
    if (character >= 'a' && character <= 'f')
        return static_cast<unsigned>(character - 'a') + 10U;
    if (character >= 'A' && character <= 'F')
        return static_cast<unsigned>(character - 'A') + 10U;
    return std::nullopt;
}

// "%XX" escapes are decoded, malformed escapes are left alone, "+" means
// space only in query strings, and invalid UTF-8 becomes U+FFFD.
std::string percent_decode(std::string_view input, bool plus_is_space = false) {
    std::string bytes;
    bytes.reserve(input.size());
    for (std::size_t index = 0; index < input.size(); ++index) {
        if (input[index] == '%' && index + 2 < input.size()) {
            const auto high = hex_value(input[index + 1]);
            const auto low = index + 2 < input.size() ? hex_value(input[index + 2]) : std::nullopt;
            if (high && low) {
                bytes.push_back(static_cast<char>((*high << 4U) | *low));
                index += 2;
                continue;
            }
        }
        bytes.push_back(plus_is_space && input[index] == '+' ? ' ' : input[index]);
    }
    return utf8::unchecked::replace_invalid(std::move(bytes));
}

// Percent-encode every byte except the RFC 3986 unreserved characters.
std::string percent_encode(std::string_view value) {
    static constexpr char digits[] = "0123456789ABCDEF";
    constexpr auto is_unreserved = [](unsigned char character) {
        return std::isalnum(character) != 0 || character == '_' || character == '-' ||
               character == '.' || character == '~';
    };
    std::string encoded;
    encoded.reserve(value.size());
    for (const unsigned char character : value) {
        if (is_unreserved(character)) {
            encoded.push_back(static_cast<char>(character));
        } else {
            encoded.push_back('%');
            encoded.push_back(digits[character >> 4U]);
            encoded.push_back(digits[character & 0x0FU]);
        }
    }
    return encoded;
}

std::vector<std::string> split(std::string_view text, char separator) {
    const std::string_view delimiter(&separator, 1);
    std::vector<std::string> parts;
    for (auto part : std::views::split(text, delimiter)) {
        parts.emplace_back(part.begin(), static_cast<std::size_t>(std::ranges::distance(part)));
    }
    return parts;
}

// Splits "/a%20b/../c?x=1" into the raw (still encoded) path and the query.
struct RequestTarget {
    std::string path;
    std::string query;
};

RequestTarget split_request_target(std::string_view target) {
    const auto question_mark = target.find('?');
    if (question_mark == std::string_view::npos)
        return {std::string(target), {}};
    return {std::string(target.substr(0, question_mark)),
            std::string(target.substr(question_mark + 1))};
}

// A URL can name a symlink, but each decoded segment must be a single name.
std::optional<std::vector<std::string>> uri_path_components(const std::string_view &raw_path) {
    if (!raw_path.starts_with('/'))
        return std::nullopt;

    std::vector<std::string> components;
    for (const auto &segment : split(raw_path, '/')) {
        if (segment.empty())
            continue;
        auto component = percent_decode(segment);
        if (component == ".." || component.find('/') != std::string::npos ||
            component.find('\0') != std::string::npos) {
            return std::nullopt;
        }
        if (component != ".")
            components.push_back(std::move(component));
    }
    return components;
}

std::string uri_path_from_components(const std::vector<std::string> &components,
                                     bool force_directory = false) {
    if (components.empty())
        return "/";
    std::string path;
    for (const auto &component : components) {
        path.push_back('/');
        path += percent_encode(component);
    }
    if (force_directory && path.back() != '/')
        path.push_back('/');
    return path;
}

// A blank query value means "no path", so "?path=" behaves like no path.
std::optional<std::string> first_query_value(std::string_view raw_query, std::string_view name) {
    for (const auto &pair : split(raw_query, '&')) {
        const auto equals = pair.find('=');
        if (equals == std::string::npos)
            continue;
        if (percent_decode(std::string_view(pair).substr(0, equals), true) != name)
            continue;
        auto value = percent_decode(std::string_view(pair).substr(equals + 1), true);
        if (!value.empty())
            return value;
    }
    return std::nullopt;
}

std::string_view strip(std::string_view text) {
    constexpr auto is_space = [](char character) {
        return character == ' ' || character == '\t' || character == '\n' || character == '\r' ||
               character == '\f' || character == '\v';
    };
    const auto first = std::ranges::find_if_not(text, is_space);
    const auto last = std::ranges::find_if_not(text | std::views::reverse, is_space).base();
    return first < last ? std::string_view(first, last) : std::string_view{};
}

std::string ascii_lower(std::string text) {
    std::ranges::transform(text, text.begin(), [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte < 0x80 ? static_cast<char>(std::tolower(byte)) : character;
    });
    return text;
}

// A wall-clock instant, stored as an ISO-8601 UTC string
// ("2026-11-18T22:00:00Z") so sidecars stay readable and timezone-explicit.
struct Timestamp {
    std::chrono::sys_seconds value{};

    [[nodiscard]] static Timestamp now() {
        return {std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now())};
    }

    auto operator<=>(const Timestamp &) const = default;
};

void to_json(json &output, const Timestamp &timestamp) {
    output = std::format("{:%Y-%m-%dT%H:%M:%SZ}", timestamp.value);
}

void from_json(const json &input, Timestamp &timestamp) {
    // Parsed by hand because std::chrono::parse is missing from some standard
    // libraries still in use (notably the libc++ shipped by Termux).
    const auto text = input.get<std::string>();
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    const bool parsed = std::sscanf(text.c_str(), "%4d-%2d-%2dT%2d:%2d:%2dZ", &year, &month, &day,
                                    &hour, &minute, &second) == 6;
    const std::chrono::year_month_day date{std::chrono::year{year},
                                           std::chrono::month{static_cast<unsigned>(month)},
                                           std::chrono::day{static_cast<unsigned>(day)}};
    if (!parsed || !date.ok() || hour > 23 || minute > 59 || second > 59) {
        throw BadRequestError("Timestamp must look like 2026-11-18T22:00:00Z: " + input.dump());
    }
    timestamp.value = std::chrono::sys_days{date} + std::chrono::hours{hour} +
                      std::chrono::minutes{minute} + std::chrono::seconds{second};
}

// Offsets are *character* (codepoint) offsets, as documented in the README.
std::int64_t codepoint_length(const std::string &text) {
    return static_cast<std::int64_t>(utf8::unchecked::distance(text.begin(), text.end()));
}

// A per-process random engine keeps UUID v4 generation pure C++, so no system
// UUID library is needed on any platform.
std::string new_uuid() {
    static std::mutex uuid_mutex;
    static std::mt19937 engine{std::random_device{}()};
    std::scoped_lock lock(uuid_mutex);
    uuids::uuid_random_generator generator(engine);
    return uuids::to_string(generator());
}

// ---------------------------------------------------------------------------
// SSH connection
// ---------------------------------------------------------------------------

struct SshOptions {
    std::string host;
    unsigned int port;
    std::optional<std::string> username;
    std::optional<std::string> password;
    std::optional<std::string> ed25519_key;
    std::optional<std::string> rsa_key;
};

struct SftpConnectionLostError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

using SessionHandle = std::unique_ptr<ssh_session_struct, decltype(&ssh_free)>;
using SftpHandle = std::unique_ptr<sftp_session_struct, decltype(&sftp_free)>;
using KeyHandle = std::unique_ptr<ssh_key_struct, decltype(&ssh_key_free)>;
using LimitsHandle = std::unique_ptr<sftp_limits_struct, decltype(&sftp_limits_free)>;

void check_ssh(int result, ssh_session session, const std::string_view &operation) {
    if (result != SSH_OK) {
        throw std::runtime_error(std::format("{}: {}", operation, ssh_get_error(session)));
    }
}

void authenticate_ssh(ssh_session session, const SshOptions &options) {
    int result;
    if (options.password) {
        result = ssh_userauth_password(session, nullptr, options.password->c_str());
    } else {
        const auto &path = options.ed25519_key ? *options.ed25519_key : options.rsa_key.value();
        const auto type = options.ed25519_key ? SSH_KEYTYPE_ED25519 : SSH_KEYTYPE_RSA;
        ssh_key imported = nullptr;
        const auto loaded =
            ssh_pki_import_privkey_file(path.c_str(), nullptr, nullptr, nullptr, &imported);
        const KeyHandle key(imported, ssh_key_free);
        if (loaded != SSH_OK || ssh_key_type(key.get()) != type) {
            throw std::runtime_error("Cannot load an unencrypted SSH key of the requested type: " +
                                     path);
        }
        result = ssh_userauth_publickey(session, nullptr, key.get());
    }

    if (result != SSH_AUTH_SUCCESS) {
        throw std::runtime_error(
            std::format("SSH authentication failed: {}", ssh_get_error(session)));
    }
}

class SftpConnection {
public:
    explicit SftpConnection(const SshOptions &options)
        : session_(ssh_new(), ssh_free), sftp_(nullptr, sftp_free), max_read_length_(0),
          broken_(false), mutex_() {
        if (!session_)
            throw std::runtime_error("Cannot allocate SSH session");
        const auto session = session_.get();
        const long timeout = 10;
        const bool read_config = false;
        const int nodelay = 1;
        check_ssh(ssh_options_set(session, SSH_OPTIONS_PROCESS_CONFIG, &read_config), session,
                  "Configure SSH session");
        // libssh consults both known-hosts files to order host key algorithms during key exchange.
        check_ssh(ssh_options_set(session, SSH_OPTIONS_KNOWNHOSTS, "/dev/null"), session,
                  "Disable user SSH known-hosts lookup");
        check_ssh(ssh_options_set(session, SSH_OPTIONS_GLOBAL_KNOWNHOSTS, "/dev/null"), session,
                  "Disable system SSH known-hosts lookup");
        check_ssh(ssh_options_set(session, SSH_OPTIONS_HOST, options.host.c_str()), session,
                  "Set SSH host");
        check_ssh(ssh_options_set(session, SSH_OPTIONS_PORT, &options.port), session,
                  "Set SSH port");
        check_ssh(ssh_options_set(session, SSH_OPTIONS_TIMEOUT, &timeout), session,
                  "Set SSH timeout");
        check_ssh(ssh_options_set(session, SSH_OPTIONS_NODELAY, &nodelay), session,
                  "Set SSH TCP_NODELAY");
        if (options.username) {
            check_ssh(ssh_options_set(session, SSH_OPTIONS_USER, options.username->c_str()),
                      session, "Set SSH username");
        }
        const auto address = std::format("{}:{}", options.host, options.port);
        check_ssh(ssh_connect(session), session, "Connect to SSH host " + address);
        const auto socket_fd = ssh_get_fd(session);
        if (socket_fd >= 0) {
            const int keepalive = 1;
            setsockopt(socket_fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
        }
        authenticate_ssh(session, options);
        sftp_.reset(sftp_new(session));
        if (!sftp_)
            throw std::runtime_error(std::format("Start SFTP: {}", ssh_get_error(session)));
        check_ssh(sftp_init(sftp_.get()), session, "Initialize SFTP");
        const LimitsHandle limits(sftp_limits(sftp_.get()), sftp_limits_free);
        if (!limits || limits->max_read_length == 0) {
            throw std::runtime_error("Query SFTP transfer limits");
        }
        max_read_length_ = static_cast<std::size_t>(
            std::min<std::uint64_t>(limits->max_read_length, sftp_read_chunk_bytes));
    }

    SftpConnection(const SftpConnection &) = delete;
    SftpConnection &operator=(const SftpConnection &) = delete;
    SftpConnection(SftpConnection &&) = delete;
    SftpConnection &operator=(SftpConnection &&) = delete;

    ~SftpConnection() {
        const bool broken = !usable_unlocked();
        sftp_.reset();
        if (session_ && ssh_is_connected(session_.get()) != 0) {
            if (broken) {
                ssh_silent_disconnect(session_.get());
            } else {
                ssh_disconnect(session_.get());
            }
        }
    }

    [[nodiscard]] bool connected() const {
        const std::scoped_lock lock(mutex_);
        return usable_unlocked();
    }

    // Must only be called while holding mutex_ (i.e. inside use()).
    [[nodiscard]] bool usable_unlocked() const {
        if (broken_)
            return false;
        const auto session = session_.get();
        const auto sftp = sftp_.get();
        if (!session || !sftp || !sftp->channel)
            return false;
        if (ssh_is_connected(session) == 0)
            return false;
        if ((ssh_get_status(session) & (SSH_CLOSED | SSH_CLOSED_ERROR)) != 0)
            return false;
        if (ssh_get_error_code(session) == SSH_FATAL)
            return false;
        if (ssh_channel_is_open(sftp->channel) == 0 || ssh_channel_is_eof(sftp->channel) != 0)
            return false;
        const auto sftp_error = sftp_get_error(sftp);
        return sftp_error != SSH_FX_NO_CONNECTION && sftp_error != SSH_FX_CONNECTION_LOST;
    }

    [[nodiscard]] std::size_t max_read_length() const noexcept { return max_read_length_; }

    // libssh allows concurrent use of separate sessions. Serialize calls on
    // this session, including calls made through its open file handles.
    template <class Operation> decltype(auto) use(Operation &&operation) {
        const std::scoped_lock lock(mutex_);
        if (!usable_unlocked()) {
            broken_ = true;
            throw SftpConnectionLostError("SSH connection lost");
        }
        return std::forward<Operation>(operation)(sftp_.get());
    }

    void close_abandoned_file(sftp_file file) noexcept {
        if (!file)
            return;
        const std::scoped_lock lock(mutex_);
        sftp_close(file);
    }

    [[nodiscard]] std::runtime_error error(sftp_session sftp, const std::string_view &operation,
                                           const fs::path &path) const {
        return std::runtime_error(format_error(sftp, operation, path));
    }

    [[noreturn]] void fail(sftp_session sftp, const std::string_view &operation,
                           const fs::path &path) {
        auto message = format_error(sftp, operation, path);
        if (!usable_unlocked() || sftp_get_error(sftp) == SSH_FX_OK) {
            broken_ = true;
            throw SftpConnectionLostError(std::move(message));
        }
        throw std::runtime_error(std::move(message));
    }

private:
    [[nodiscard]] std::string format_error(sftp_session sftp, const std::string_view &operation,
                                           const fs::path &path) const {
        return std::format("{} {}: SFTP status {} ({})", operation, path.string(),
                           sftp_get_error(sftp), ssh_get_error(session_.get()));
    }

    SessionHandle session_;
    SftpHandle sftp_;
    std::size_t max_read_length_;
    bool broken_;
    mutable std::mutex mutex_;
};

class SftpClient {
public:
    explicit SftpClient(const SshOptions &options) : options_(options), mutex_(), connection_() {
        if (ssh_init() != SSH_OK)
            throw std::runtime_error("Cannot initialize libssh");
    }

    SftpClient(const SftpClient &) = delete;
    SftpClient &operator=(const SftpClient &) = delete;
    SftpClient(SftpClient &&) = delete;
    SftpClient &operator=(SftpClient &&) = delete;

    ~SftpClient() {
        connection_.reset();
        ssh_finalize();
    }

    [[nodiscard]] std::shared_ptr<SftpConnection> connection() const {
        const std::scoped_lock lock(mutex_);
        if (!connection_ || !connection_->connected()) {
            connection_.reset();
            connection_ = std::make_shared<SftpConnection>(options_);
        }
        return connection_;
    }

    [[nodiscard]] std::shared_ptr<SftpConnection>
    reconnect(const std::shared_ptr<SftpConnection> &failed) const {
        const std::scoped_lock lock(mutex_);
        if (connection_ == failed || (connection_ && !connection_->connected())) {
            connection_.reset();
        }
        if (!connection_) {
            connection_ = std::make_shared<SftpConnection>(options_);
        }
        return connection_;
    }

    template <class Operation>
    auto use(Operation &&operation) const
        -> decltype(operation(std::declval<SftpConnection &>(), nullptr)) {
        const auto first = connection();
        try {
            return first->use([&](sftp_session sftp) { return operation(*first, sftp); });
        } catch (const SftpConnectionLostError &) {
            const auto second = reconnect(first);
            return second->use([&](sftp_session sftp) { return operation(*second, sftp); });
        }
    }

private:
    SshOptions options_;
    mutable std::mutex mutex_;
    mutable std::shared_ptr<SftpConnection> connection_;
};

// ---------------------------------------------------------------------------
// SFTP filesystem
// ---------------------------------------------------------------------------

struct DirectoryEntry {
    fs::path name;
    fs::file_status status;
};

struct FileInfo {
    fs::file_status status;
    std::optional<std::uint64_t> size;
};

struct PendingSftpRead {
    sftp_aio handle;
    std::size_t offset;
    std::size_t length;
};

using SftpAttributes = std::unique_ptr<sftp_attributes_struct, decltype(&sftp_attributes_free)>;

bool sftp_path_missing(sftp_session sftp) {
    const auto error = sftp_get_error(sftp);
    return error == SSH_FX_NO_SUCH_FILE || error == SSH_FX_NO_SUCH_PATH;
}

fs::file_status sftp_file_status(const sftp_attributes_struct &attributes) {
    if (attributes.flags & SSH_FILEXFER_ATTR_PERMISSIONS) {
        const auto mode = attributes.permissions;
        const auto permissions = static_cast<fs::perms>(mode & 07777);
        if (S_ISREG(mode))
            return fs::file_status(fs::file_type::regular, permissions);
        if (S_ISDIR(mode))
            return fs::file_status(fs::file_type::directory, permissions);
        if (S_ISLNK(mode))
            return fs::file_status(fs::file_type::symlink, permissions);
        return fs::file_status(fs::file_type::unknown, permissions);
    }
    switch (attributes.type) {
    case SSH_FILEXFER_TYPE_REGULAR:
        return fs::file_status(fs::file_type::regular);
    case SSH_FILEXFER_TYPE_DIRECTORY:
        return fs::file_status(fs::file_type::directory);
    case SSH_FILEXFER_TYPE_SYMLINK:
        return fs::file_status(fs::file_type::symlink);
    default:
        return fs::file_status(fs::file_type::unknown);
    }
}

class SftpFile {
public:
    SftpFile(const SftpClient &client, const fs::path &path, int flags)
        : client_(client), path_(path), flags_(flags), connection_(), file_(nullptr) {
        open_file();
    }

    SftpFile(const SftpFile &) = delete;
    SftpFile &operator=(const SftpFile &) = delete;
    SftpFile(SftpFile &&other) noexcept
        : client_(other.client_), path_(std::move(other.path_)), flags_(other.flags_),
          connection_(std::move(other.connection_)), file_(std::exchange(other.file_, nullptr)) {}
    SftpFile &operator=(SftpFile &&) = delete;

    ~SftpFile() { abandon_handle(); }

    [[nodiscard]] std::uint64_t size() const {
        try {
            return size_once();
        } catch (const SftpConnectionLostError &) {
            if (!readonly())
                throw;
            reopen_readonly();
            return size_once();
        }
    }

    std::size_t read(std::uint64_t offset, const std::span<char> &buffer) {
        if (buffer.empty())
            return 0;
        try {
            return read_once(offset, buffer);
        } catch (const SftpConnectionLostError &) {
            if (!readonly())
                throw;
            reopen_readonly();
            return read_once(offset, buffer);
        }
    }

    std::size_t write(const std::string_view &bytes) {
        if (bytes.empty())
            return 0;
        return connection_->use([&](sftp_session sftp) {
            const auto count = sftp_write(file_, bytes.data(), bytes.size());
            if (count <= 0)
                connection_->fail(sftp, "Write", path_);
            return static_cast<std::size_t>(count);
        });
    }

    void close() {
        if (!file_)
            return;
        try {
            connection_->use([this](sftp_session sftp) {
                if (sftp_close(std::exchange(file_, nullptr)) != SSH_OK) {
                    connection_->fail(sftp, "Close", path_);
                }
            });
        } catch (...) {
            abandon_handle();
            throw;
        }
    }

private:
    [[nodiscard]] bool readonly() const noexcept { return (flags_ & O_ACCMODE) == O_RDONLY; }

    [[nodiscard]] sftp_file open_handle(SftpConnection &connection) const {
        return connection.use([this, &connection](sftp_session sftp) {
            const auto handle = sftp_open(sftp, path_.c_str(), flags_, 0666);
            if (!handle)
                connection.fail(sftp, "Open", path_);
            return handle;
        });
    }

    void open_file() {
        auto first = client_.connection();
        try {
            file_ = open_handle(*first);
            connection_ = std::move(first);
        } catch (const SftpConnectionLostError &) {
            auto second = client_.reconnect(first);
            file_ = open_handle(*second);
            connection_ = std::move(second);
        }
    }

    void abandon_handle() const noexcept {
        if (file_)
            connection_->close_abandoned_file(std::exchange(file_, nullptr));
    }

    void reopen_readonly() const {
        const auto failed = connection_;
        abandon_handle();
        auto refreshed = client_.reconnect(failed);
        file_ = open_handle(*refreshed);
        connection_ = std::move(refreshed);
    }

    [[nodiscard]] std::uint64_t size_once() const {
        return connection_->use([this](sftp_session sftp) {
            const SftpAttributes attributes(sftp_fstat(file_), sftp_attributes_free);
            if (!attributes)
                connection_->fail(sftp, "Get file size for", path_);
            if (!fs::is_regular_file(sftp_file_status(*attributes)) ||
                !(attributes->flags & SSH_FILEXFER_ATTR_SIZE)) {
                throw std::runtime_error("Cannot get size of regular file: " + path_.string());
            }
            return attributes->size;
        });
    }

    std::size_t read_once(std::uint64_t offset, const std::span<char> &buffer) const {
        return connection_->use([&](sftp_session sftp) {
            if (sftp_seek64(file_, offset) != SSH_OK)
                connection_->fail(sftp, "Seek", path_);

            const auto max_chunk = connection_->max_read_length();
            std::deque<PendingSftpRead> pending;
            std::size_t queued = 0;
            std::size_t total = 0;
            bool continuous = true;
            bool failed = false;

            const auto fill_pipeline = [&] {
                while (!failed && continuous && pending.size() < sftp_pipeline_depth &&
                       queued < buffer.size()) {
                    const auto chunk = std::min(buffer.size() - queued, max_chunk);
                    sftp_aio aio = nullptr;
                    const auto requested = sftp_aio_begin_read(file_, chunk, &aio);
                    if (requested <= 0) {
                        failed = true;
                        break;
                    }
                    const auto length = static_cast<std::size_t>(requested);
                    pending.push_back(PendingSftpRead{aio, queued, length});
                    queued += length;
                }
            };

            fill_pipeline();
            while (!pending.empty()) {
                auto request = pending.front();
                pending.pop_front();
                if (failed && !connection_->usable_unlocked()) {
                    sftp_aio_free(request.handle);
                    continue;
                }
                const auto count = sftp_aio_wait_read(
                    &request.handle, buffer.data() + request.offset, request.length);
                if (count < 0) {
                    failed = true;
                    continue;
                }
                const auto received = static_cast<std::size_t>(count);
                if (continuous) {
                    total += received;
                    if (received < request.length)
                        continuous = false;
                }
                fill_pipeline();
            }
            if (failed)
                connection_->fail(sftp, "Read", path_);
            return total;
        });
    }

    const SftpClient &client_;
    fs::path path_;
    int flags_;
    mutable std::shared_ptr<SftpConnection> connection_;
    mutable sftp_file file_;
};

class SshFilesystem {
public:
    explicit SshFilesystem(const SshOptions &options) : client_(options) {}

    SshFilesystem(const SshFilesystem &) = delete;
    SshFilesystem &operator=(const SshFilesystem &) = delete;
    SshFilesystem(SshFilesystem &&) = delete;
    SshFilesystem &operator=(SshFilesystem &&) = delete;
    ~SshFilesystem() = default;

    [[nodiscard]] std::optional<fs::path> canonical(const fs::path &path) const {
        return client_.use(
            [&](SftpConnection &connection, sftp_session sftp) -> std::optional<fs::path> {
                const std::unique_ptr<char, decltype(&ssh_string_free_char)> resolved(
                    sftp_canonicalize_path(sftp, path.c_str()), ssh_string_free_char);
                if (resolved)
                    return fs::path(resolved.get());
                if (connection.usable_unlocked() && sftp_path_missing(sftp))
                    return std::nullopt;
                connection.fail(sftp, "Resolve", path);
            });
    }

    [[nodiscard]] FileInfo stat(const fs::path &path, bool follow) const {
        return client_.use([&](SftpConnection &connection, sftp_session sftp) {
            const auto stat_fn = follow ? sftp_stat : sftp_lstat;
            const SftpAttributes attributes(stat_fn(sftp, path.c_str()), sftp_attributes_free);
            if (attributes) {
                const auto file_status = sftp_file_status(*attributes);
                const auto file_size = (attributes->flags & SSH_FILEXFER_ATTR_SIZE)
                                           ? std::optional<std::uint64_t>(attributes->size)
                                           : std::nullopt;
                return FileInfo{file_status, file_size};
            }
            if (connection.usable_unlocked() && sftp_path_missing(sftp))
                return FileInfo{fs::file_status(fs::file_type::not_found), std::nullopt};
            connection.fail(sftp, "Stat", path);
        });
    }

    [[nodiscard]] std::vector<DirectoryEntry> list(const fs::path &path) const {
        return client_.use([&](SftpConnection &connection, sftp_session sftp) {
            std::unique_ptr<sftp_dir_struct, decltype(&sftp_closedir)> directory(
                sftp_opendir(sftp, path.c_str()), sftp_closedir);
            if (!directory)
                connection.fail(sftp, "Open directory", path);

            std::vector<DirectoryEntry> entries;
            while (const SftpAttributes entry{sftp_readdir(sftp, directory.get()),
                                              sftp_attributes_free}) {
                if (!entry->name)
                    continue;
                const std::string_view name(entry->name);
                if (name.empty() || name == "." || name == ".." ||
                    name.find('/') != std::string_view::npos)
                    continue;
                entries.push_back({fs::path(name), sftp_file_status(*entry)});
            }
            if (!sftp_dir_eof(directory.get()))
                connection.fail(sftp, "Read directory", path);
            if (sftp_closedir(directory.release()) != SSH_OK) {
                connection.fail(sftp, "Close directory", path);
            }
            return entries;
        });
    }

    [[nodiscard]] SftpFile open(const fs::path &path, int flags) const {
        return SftpFile(client_, path, flags);
    }

    [[nodiscard]] bool create_directory(const fs::path &path) const {
        return client_.use([&](SftpConnection &connection, sftp_session sftp) {
            if (sftp_mkdir(sftp, path.c_str(), 0777) == SSH_OK)
                return true;
            if (!connection.usable_unlocked() || sftp_get_error(sftp) == SSH_FX_OK)
                connection.fail(sftp, "Create directory", path);
            if (sftp_get_error(sftp) == SSH_FX_FILE_ALREADY_EXISTS)
                return false;

            // SFTP v3 servers can report an existing name as a generic failure.
            const auto failure = connection.error(sftp, "Create directory", path);
            const SftpAttributes existing(sftp_lstat(sftp, path.c_str()), sftp_attributes_free);
            if (existing)
                return false;
            if (!connection.usable_unlocked() || sftp_get_error(sftp) == SSH_FX_OK)
                connection.fail(sftp, "Create directory", path);
            throw failure;
        });
    }

    void rename(const fs::path &source, const fs::path &destination) const {
        client_.use([&](SftpConnection &connection, sftp_session sftp) {
            // libssh uses posix-rename@openssh.com when the server offers it.
            if (sftp_rename(sftp, source.c_str(), destination.c_str()) != SSH_OK) {
                connection.fail(sftp, "Replace", destination);
            }
        });
    }

    void permissions(const fs::path &path, fs::perms mode) const {
        client_.use([&](SftpConnection &connection, sftp_session sftp) {
            if (sftp_chmod(sftp, path.c_str(), static_cast<mode_t>(mode)) != SSH_OK) {
                connection.fail(sftp, "Set permissions on", path);
            }
        });
    }

    void remove(const fs::path &path) const {
        client_.use([&](SftpConnection &connection, sftp_session sftp) {
            if (sftp_unlink(sftp, path.c_str()) != SSH_OK &&
                (!connection.usable_unlocked() || !sftp_path_missing(sftp))) {
                connection.fail(sftp, "Remove", path);
            }
        });
    }

private:
    SftpClient client_;
};

// ---------------------------------------------------------------------------
// Local file I/O
// ---------------------------------------------------------------------------

class LocalFile {
public:
    LocalFile(const fs::path &path, int flags)
        : path_(path), descriptor_(open_file(path_, flags)) {}

    LocalFile(const LocalFile &) = delete;
    LocalFile &operator=(const LocalFile &) = delete;
    LocalFile(LocalFile &&other) noexcept
        : path_(std::move(other.path_)), descriptor_(std::exchange(other.descriptor_, -1)) {}
    LocalFile &operator=(LocalFile &&) = delete;

    ~LocalFile() {
        if (descriptor_ >= 0)
            ::close(descriptor_);
    }

    [[nodiscard]] std::uint64_t size() const {
        struct stat status{};
        if (fstat(descriptor_, &status) < 0)
            fail("Get file size for");
        if (!S_ISREG(status.st_mode)) {
            throw std::runtime_error("Cannot get size of regular file: " + path_.string());
        }
        return static_cast<std::uint64_t>(status.st_size);
    }

    std::size_t read(std::uint64_t offset, const std::span<char> &buffer) {
        ssize_t count;
        do {
            count = pread(descriptor_, buffer.data(), buffer.size(), static_cast<off_t>(offset));
        } while (count < 0 && errno == EINTR);
        if (count < 0)
            fail("Read");
        return static_cast<std::size_t>(count);
    }

    std::size_t write(const std::string_view &bytes) {
        ssize_t count;
        do {
            count = ::write(descriptor_, bytes.data(), bytes.size());
        } while (count < 0 && errno == EINTR);
        if (count < 0)
            fail("Write");
        if (count == 0)
            throw std::runtime_error("Cannot write file: " + path_.string());
        return static_cast<std::size_t>(count);
    }

    void close() {
        if (::close(std::exchange(descriptor_, -1)) < 0)
            fail("Close");
    }

private:
    static int open_file(const fs::path &path, int flags) {
        int descriptor;
        do {
            descriptor = ::open(path.c_str(), flags | O_CLOEXEC | O_NONBLOCK, 0666);
        } while (descriptor < 0 && errno == EINTR);
        if (descriptor < 0) {
            const std::error_code error(errno, std::generic_category());
            throw fs::filesystem_error("Open", path, error);
        }
        return descriptor;
    }

    [[noreturn]] void fail(const char *operation) const {
        const std::error_code error(errno, std::generic_category());
        throw fs::filesystem_error(operation, path_, error);
    }

    fs::path path_;
    int descriptor_;
};

bool local_path_missing(const std::error_code &error) {
    return error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory;
}

// ---------------------------------------------------------------------------
// Storage operations
// ---------------------------------------------------------------------------

// HTTP handlers and the annotation store share this file interface.
class OpenFile {
public:
    explicit OpenFile(LocalFile &&file) : file_(std::move(file)) {}
    explicit OpenFile(SftpFile &&file) : file_(std::move(file)) {}

    OpenFile(const OpenFile &) = delete;
    OpenFile &operator=(const OpenFile &) = delete;
    OpenFile(OpenFile &&) = default;
    OpenFile &operator=(OpenFile &&) = delete;
    ~OpenFile() = default;

    [[nodiscard]] std::uint64_t size() const {
        return std::visit([](const auto &file) { return file.size(); }, file_);
    }

    std::size_t read(std::uint64_t offset, const std::span<char> &buffer) {
        return std::visit([&](auto &file) { return file.read(offset, buffer); }, file_);
    }

    void write(const std::string_view &bytes) {
        auto remaining = bytes;
        while (!remaining.empty()) {
            const auto written =
                std::visit([&](auto &file) { return file.write(remaining); }, file_);
            remaining.remove_prefix(written);
        }
    }

    void close() {
        std::visit([](auto &file) { file.close(); }, file_);
    }

private:
    std::variant<LocalFile, SftpFile> file_;
};

class Storage {
public:
    explicit Storage(const SshOptions &options)
        : remote_(options.host.empty() ? nullptr : std::make_unique<SshFilesystem>(options)) {}

    Storage(const Storage &) = delete;
    Storage &operator=(const Storage &) = delete;
    Storage(Storage &&) = delete;
    Storage &operator=(Storage &&) = delete;
    ~Storage() = default;

    [[nodiscard]] std::optional<fs::path> canonical(const fs::path &path) const {
        if (remote_)
            return remote_->canonical(path);
        std::error_code error;
        const auto resolved = fs::canonical(path, error);
        if (local_path_missing(error) || error == std::errc::too_many_symbolic_link_levels) {
            return std::nullopt;
        }
        if (error)
            throw fs::filesystem_error("Resolve", path, error);
        return resolved;
    }

    [[nodiscard]] FileInfo stat(const fs::path &path, bool follow = true) const {
        if (remote_)
            return remote_->stat(path, follow);
        std::error_code error;
        const auto file_status = follow ? fs::status(path, error) : fs::symlink_status(path, error);
        if (error && !local_path_missing(error))
            throw fs::filesystem_error("Stat", path, error);
        std::optional<std::uint64_t> size;
        if (fs::is_regular_file(file_status)) {
            const auto bytes = fs::file_size(path, error);
            if (!error)
                size = bytes;
        }
        return FileInfo{file_status, size};
    }

    [[nodiscard]] fs::file_status status(const fs::path &path, bool follow = true) const {
        return stat(path, follow).status;
    }

    [[nodiscard]] std::vector<DirectoryEntry> list(const fs::path &path) const {
        if (remote_)
            return remote_->list(path);
        std::vector<DirectoryEntry> entries;
        for (const auto &entry : fs::directory_iterator(path)) {
            entries.push_back({entry.path().filename(), entry.symlink_status()});
        }
        return entries;
    }

    [[nodiscard]] OpenFile open_read(const fs::path &path) const { return open(path, O_RDONLY); }

    [[nodiscard]] OpenFile create(const fs::path &path) const {
        return open(path, O_WRONLY | O_CREAT | O_EXCL);
    }

    [[nodiscard]] bool create_directory(const fs::path &path) const {
        if (remote_)
            return remote_->create_directory(path);
        std::error_code error;
        const auto created = fs::create_directory(path, error);
        if (error == std::errc::file_exists)
            return false;
        if (error)
            throw fs::filesystem_error("Create directory", path, error);
        return created;
    }

    void rename(const fs::path &source, const fs::path &destination) const {
        if (remote_) {
            remote_->rename(source, destination);
        } else {
            fs::rename(source, destination);
        }
    }

    void permissions(const fs::path &path, fs::perms mode) const {
        if (remote_) {
            remote_->permissions(path, mode);
        } else {
            fs::permissions(path, mode);
        }
    }

    void remove(const fs::path &path) const {
        if (remote_) {
            remote_->remove(path);
        } else {
            fs::remove(path);
        }
    }

private:
    [[nodiscard]] OpenFile open(const fs::path &path, int flags) const {
        if (remote_)
            return OpenFile(remote_->open(path, flags));
        return OpenFile(LocalFile(path, flags));
    }

    std::unique_ptr<SshFilesystem> remote_;
};

// ---------------------------------------------------------------------------
// File helpers
// ---------------------------------------------------------------------------

std::string read_file(const Storage &storage, const fs::path &path,
                      const std::optional<std::uint64_t> &known_size = std::nullopt) {
    auto file = storage.open_read(path);
    const auto size = static_cast<std::size_t>(known_size ? *known_size : file.size());
    std::string content(size, '\0');
    std::size_t offset = 0;
    while (offset < size) {
        const auto chunk = std::min(size - offset, download_chunk_bytes);
        const auto count = file.read(offset, std::span<char>(content.data() + offset, chunk));
        if (count == 0) {
            content.resize(offset);
            break;
        }
        offset += count;
    }
    return content;
}

// An unfinished upload or sidecar is removed on scope exit.
class TemporaryFile {
public:
    TemporaryFile(const Storage &storage, const fs::path &destination)
        : storage_(storage), destination_(destination),
          temporary_(destination.parent_path() /
                     std::format("{}{}.part", temporary_file_prefix, new_uuid())),
          output_(storage_.create(temporary_)), committed_(false) {}

    TemporaryFile(const TemporaryFile &) = delete;
    TemporaryFile &operator=(const TemporaryFile &) = delete;
    TemporaryFile(TemporaryFile &&) = delete;
    TemporaryFile &operator=(TemporaryFile &&) = delete;

    ~TemporaryFile() {
        if (committed_)
            return;
        output_.reset();
        try {
            storage_.remove(temporary_);
        } catch (const std::exception &error) {
            std::cerr << "Cannot remove temporary file: " << error.what() << '\n';
        }
    }

    void write(const std::string_view &bytes) { output_->write(bytes); }

    void commit(fs::perms mode = fs::perms::unknown) {
        output_->close();
        output_.reset();
        if (mode != fs::perms::unknown)
            storage_.permissions(temporary_, mode);
        storage_.rename(temporary_, destination_);
        committed_ = true;
    }

private:
    const Storage &storage_;
    fs::path destination_;
    fs::path temporary_;
    std::optional<OpenFile> output_;
    bool committed_;
};

void write_file_once(const Storage &storage, const fs::path &destination, std::string_view content,
                     fs::perms mode) {
    TemporaryFile output(storage, destination);
    output.write(content);
    output.commit(mode);
}

void write_file_atomically(const Storage &storage, const fs::path &destination,
                           std::string_view content, fs::perms mode = fs::perms::unknown) {
    try {
        write_file_once(storage, destination, content, mode);
    } catch (const SftpConnectionLostError &) {
        write_file_once(storage, destination, content, mode);
    }
}

// ---------------------------------------------------------------------------
// Raster image inspection
//
// Formats are detected from the file's content, never its name, and every file
// is decoded once so a corrupt image is rejected instead of rendered blank.
// ---------------------------------------------------------------------------

struct RasterFormat {
    enum class Kind { png, jpeg, webp, gif };

    Kind kind;

    [[nodiscard]] std::string_view name() const {
        switch (kind) {
        case Kind::png:
            return "png";
        case Kind::jpeg:
            return "jpeg";
        case Kind::webp:
            return "webp";
        case Kind::gif:
            return "gif";
        }
        return "unknown";
    }
};

std::optional<RasterFormat> sniff_raster_format(std::string_view bytes) {
    static constexpr std::array<char, 8> png_signature{'\x89', 'P',  'N',    'G',
                                                       '\r',   '\n', '\x1a', '\n'};
    const auto starts_with_bytes = [bytes](std::string_view prefix) {
        return bytes.size() >= prefix.size() && bytes.starts_with(prefix);
    };

    if (bytes.size() >= png_signature.size() &&
        std::equal(png_signature.begin(), png_signature.end(), bytes.begin())) {
        return RasterFormat{RasterFormat::Kind::png};
    }
    if (starts_with_bytes(std::string_view("\xFF\xD8\xFF", 3))) {
        return RasterFormat{RasterFormat::Kind::jpeg};
    }
    if (starts_with_bytes("GIF87a") || starts_with_bytes("GIF89a")) {
        return RasterFormat{RasterFormat::Kind::gif};
    }
    if (starts_with_bytes("RIFF") && bytes.size() >= 12 && bytes.substr(8, 4) == "WEBP") {
        return RasterFormat{RasterFormat::Kind::webp};
    }
    return std::nullopt;
}

// --- libpng ---------------------------------------------------------------

struct PngMemoryReader {
    const std::uint8_t *data;
    std::size_t size;
    std::size_t offset;
};

void png_read_from_memory(png_structp png, png_bytep output, png_size_t count) {
    auto *reader = static_cast<PngMemoryReader *>(png_get_io_ptr(png));
    const auto remaining = reader->size - reader->offset;
    const auto take = std::min<std::size_t>(count, remaining);
    std::memcpy(output, reader->data + reader->offset, take);
    reader->offset += take;
    if (take < count)
        png_error(png, "unexpected end of PNG data");
}

[[noreturn]] void png_fail(png_structp png, png_const_charp) { png_longjmp(png, 1); }

void png_ignore_warning(png_structp, png_const_charp) {}

bool png_is_decodable(std::string_view bytes) {
    png_structp png =
        png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, png_fail, png_ignore_warning);
    if (png == nullptr)
        return false;
    png_infop info = png_create_info_struct(png);
    if (info == nullptr) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        return false;
    }

    PngMemoryReader reader{reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size(), 0};
    // libpng reports errors with longjmp, so anything it may have touched must
    // be either heap-allocated or volatile to stay valid in the error path.
    png_byte *volatile row_buffer = nullptr;
    volatile bool decodable = false;

    if (setjmp(png_jmpbuf(png)) == 0) {
        png_set_read_fn(png, &reader, png_read_from_memory);
        png_read_info(png, info);
        png_uint_32 width = 0;
        png_uint_32 height = 0;
        int depth = 0;
        int color_type = 0;
        png_get_IHDR(png, info, &width, &height, &depth, &color_type, nullptr, nullptr, nullptr);
        if (width > 0 && height > 0) {
            const int passes = png_set_interlace_handling(png);
            png_read_update_info(png, info);
            row_buffer = static_cast<png_byte *>(std::calloc(png_get_rowbytes(png, info), 1));
            if (row_buffer != nullptr) {
                for (int pass = 0; pass < passes; ++pass) {
                    for (png_uint_32 row = 0; row < height; ++row) {
                        png_read_row(png, row_buffer, nullptr);
                    }
                }
                png_read_end(png, nullptr);
                decodable = true;
            }
        }
    }

    std::free(const_cast<png_byte *>(row_buffer));
    png_destroy_read_struct(&png, &info, nullptr);
    return decodable != 0;
}

// --- libjpeg --------------------------------------------------------------

struct JpegErrorManager {
    jpeg_error_mgr base; // must stay first: libjpeg casts back to it
    std::jmp_buf jump;
};

void jpeg_fail(j_common_ptr info) {
    auto *manager = reinterpret_cast<JpegErrorManager *>(info->err);
    std::longjmp(manager->jump, 1);
}

void jpeg_ignore_message(j_common_ptr, int) {}

bool jpeg_is_decodable(std::string_view bytes) {
    // Allocated on the heap because libjpeg longjmps out of its own frames.
    auto *info =
        static_cast<jpeg_decompress_struct *>(std::calloc(1, sizeof(jpeg_decompress_struct)));
    auto *manager = static_cast<JpegErrorManager *>(std::calloc(1, sizeof(JpegErrorManager)));
    if (info == nullptr || manager == nullptr) {
        std::free(info);
        std::free(manager);
        return false;
    }

    info->err = jpeg_std_error(&manager->base);
    manager->base.error_exit = jpeg_fail;
    manager->base.emit_message = jpeg_ignore_message;

    unsigned char *volatile row_buffer = nullptr;
    volatile bool decodable = false;
    volatile bool created = false;

    if (setjmp(manager->jump) == 0) {
        jpeg_create_decompress(info);
        created = true;
        jpeg_mem_src(info, reinterpret_cast<const unsigned char *>(bytes.data()),
                     static_cast<unsigned long>(bytes.size()));
        jpeg_read_header(info, TRUE);
        if (info->image_width > 0 && info->image_height > 0) {
            jpeg_start_decompress(info);
            const auto stride = static_cast<std::size_t>(info->output_width) *
                                static_cast<std::size_t>(info->output_components);
            row_buffer = static_cast<unsigned char *>(std::calloc(stride, 1));
            if (row_buffer != nullptr) {
                while (info->output_scanline < info->output_height) {
                    JSAMPROW rows[1] = {const_cast<unsigned char *>(row_buffer)};
                    if (jpeg_read_scanlines(info, rows, 1) != 1)
                        break;
                }
                jpeg_finish_decompress(info);
                decodable = true;
            }
        }
    }

    if (created != 0)
        jpeg_destroy_decompress(info);
    std::free(const_cast<unsigned char *>(row_buffer));
    std::free(info);
    std::free(manager);
    return decodable != 0;
}

// --- libwebp --------------------------------------------------------------

bool webp_is_decodable(std::string_view bytes) {
    int width = 0;
    int height = 0;
    return WebPGetInfo(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size(), &width,
                       &height) != 0 &&
           width > 0 && height > 0;
}

// --- giflib ---------------------------------------------------------------

struct GifMemoryReader {
    const std::uint8_t *data;
    std::size_t size;
    std::size_t offset;
};

int gif_read_from_memory(GifFileType *gif, GifByteType *output, int count) {
    // giflib passes the user pointer back unchanged, so the reader survives
    // being stored in the GifFileType.
    auto *reader = static_cast<GifMemoryReader *>(gif->UserData);
    const auto remaining = reader->size - reader->offset;
    const auto take = std::min<std::size_t>(static_cast<std::size_t>(count), remaining);
    std::memcpy(output, reader->data + reader->offset, take);
    reader->offset += take;
    return static_cast<int>(take);
}

bool gif_is_decodable(std::string_view bytes) {
    GifMemoryReader reader{reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size(), 0};
    int error = 0;
    GifFileType *gif = DGifOpen(&reader, gif_read_from_memory, &error);
    if (gif == nullptr)
        return false;
    const bool decodable =
        DGifSlurp(gif) == GIF_OK && gif->ImageCount > 0 && gif->SWidth > 0 && gif->SHeight > 0;
    DGifCloseFile(gif, &error);
    return decodable;
}

bool raster_is_decodable(const RasterFormat &format, std::string_view bytes) {
    switch (format.kind) {
    case RasterFormat::Kind::png:
        return png_is_decodable(bytes);
    case RasterFormat::Kind::jpeg:
        return jpeg_is_decodable(bytes);
    case RasterFormat::Kind::webp:
        return webp_is_decodable(bytes);
    case RasterFormat::Kind::gif:
        return gif_is_decodable(bytes);
    }
    return false;
}

std::string_view supported_raster_formats() { return "PNG, JPEG, WebP, GIF"; }

// ---------------------------------------------------------------------------
// Documents
//
// A file is either UTF-8 text or a raster image, decided by its content. The
// loaded document carries whatever later work needs and nothing else.
// ---------------------------------------------------------------------------

struct TextDocument {
    static constexpr std::string_view kind = "text";

    std::string text;
};

void to_json(json &output, const TextDocument &document) {
    output = json{{"kind", TextDocument::kind}, {"text", document.text}};
}

void from_json(const json &input, TextDocument &document) {
    if (input.contains("kind") && input.at("kind").get<std::string>() != TextDocument::kind) {
        throw BadRequestError("Expected a text document");
    }
    document.text = input.at("text").get<std::string>();
}

struct RasterImageDocument {
    RasterFormat format;
};

using LoadedDocument = std::variant<TextDocument, RasterImageDocument>;

LoadedDocument load_document(const Storage &storage, const fs::path &path) {
    auto bytes = read_file(storage, path);
    if (const auto format = sniff_raster_format(bytes)) {
        if (!raster_is_decodable(*format, bytes)) {
            throw UnsupportedFileError(
                std::format("Cannot decode {} image: {}", format->name(), path.string()));
        }
        return RasterImageDocument{*format};
    }
    if (!utf8::is_valid(bytes.begin(), bytes.end())) {
        throw UnsupportedFileError(
            std::format("Only UTF-8 text files and {} images are supported: {}",
                        supported_raster_formats(), path.string()));
    }
    return TextDocument{std::move(bytes)};
}

// nlohmann prefixes its messages with "[json.exception.type_error.302] ".
std::string_view json_message(const json::exception &error) {
    const std::string_view message = error.what();
    const auto close = message.find("] ");
    return message.starts_with('[') && close != std::string_view::npos ? message.substr(close + 2)
                                                                       : message;
}

// ---------------------------------------------------------------------------
// Text annotations
// ---------------------------------------------------------------------------

struct TextAnnotation {
    std::string id;
    std::int64_t start;
    std::int64_t end;
    std::string comment;
    Timestamp created_at;
    Timestamp updated_at;
};

void to_json(json &output, const TextAnnotation &annotation) {
    output = json{{"id", annotation.id},
                  {"start", annotation.start},
                  {"end", annotation.end},
                  {"comment", annotation.comment},
                  {"created_at", annotation.created_at},
                  {"updated_at", annotation.updated_at}};
}

void from_json(const json &input, TextAnnotation &annotation) {
    annotation.id = input.value("id", std::string{});
    annotation.start = input.at("start").get<std::int64_t>();
    annotation.end = input.at("end").get<std::int64_t>();
    annotation.comment = input.value("comment", std::string{});
    annotation.created_at = input.at("created_at").get<Timestamp>();
    annotation.updated_at = input.at("updated_at").get<Timestamp>();
}

// Document order: by position, then by id as a stable tiebreak. A projection
// keeps TextAnnotation a plain data struct and still lets std::ranges::sort work.
auto annotation_position(const TextAnnotation &annotation) {
    return std::tie(annotation.start, annotation.end, annotation.id);
}

// ---------------------------------------------------------------------------
// Image annotations
//
// Each shape is its own type with the fields its JSON form has, so a value of
// the wrong kind cannot carry fields it should not have.
// ---------------------------------------------------------------------------

struct Point {
    double x;
    double y;
};

void to_json(json &output, const Point &point) { output = json{{"x", point.x}, {"y", point.y}}; }

void from_json(const json &input, Point &point) {
    point.x = input.at("x").get<double>();
    point.y = input.at("y").get<double>();
}

struct RectangleAnnotation {
    static constexpr std::string_view type_name = "rectangle";

    std::string id;
    double x;
    double y;
    double width;
    double height;
    std::string line_color;
    double line_width;
    Timestamp created_at;
    Timestamp updated_at;
};

void to_json(json &output, const RectangleAnnotation &annotation) {
    output = json{{"id", annotation.id},
                  {"type", RectangleAnnotation::type_name},
                  {"x", annotation.x},
                  {"y", annotation.y},
                  {"width", annotation.width},
                  {"height", annotation.height},
                  {"line_color", annotation.line_color},
                  {"line_width", annotation.line_width},
                  {"created_at", annotation.created_at},
                  {"updated_at", annotation.updated_at}};
}

void from_json(const json &input, RectangleAnnotation &annotation) {
    annotation.id = input.value("id", std::string{});
    annotation.x = input.at("x").get<double>();
    annotation.y = input.at("y").get<double>();
    annotation.width = input.at("width").get<double>();
    annotation.height = input.at("height").get<double>();
    annotation.line_color = input.at("line_color").get<std::string>();
    annotation.line_width = input.at("line_width").get<double>();
    annotation.created_at = input.at("created_at").get<Timestamp>();
    annotation.updated_at = input.at("updated_at").get<Timestamp>();
}

struct EllipseAnnotation {
    static constexpr std::string_view type_name = "ellipse";

    std::string id;
    double cx;
    double cy;
    double rx;
    double ry;
    std::string line_color;
    double line_width;
    Timestamp created_at;
    Timestamp updated_at;
};

void to_json(json &output, const EllipseAnnotation &annotation) {
    output = json{{"id", annotation.id},
                  {"type", EllipseAnnotation::type_name},
                  {"cx", annotation.cx},
                  {"cy", annotation.cy},
                  {"rx", annotation.rx},
                  {"ry", annotation.ry},
                  {"line_color", annotation.line_color},
                  {"line_width", annotation.line_width},
                  {"created_at", annotation.created_at},
                  {"updated_at", annotation.updated_at}};
}

void from_json(const json &input, EllipseAnnotation &annotation) {
    annotation.id = input.value("id", std::string{});
    annotation.cx = input.at("cx").get<double>();
    annotation.cy = input.at("cy").get<double>();
    annotation.rx = input.at("rx").get<double>();
    annotation.ry = input.at("ry").get<double>();
    annotation.line_color = input.at("line_color").get<std::string>();
    annotation.line_width = input.at("line_width").get<double>();
    annotation.created_at = input.at("created_at").get<Timestamp>();
    annotation.updated_at = input.at("updated_at").get<Timestamp>();
}

struct LineSegmentAnnotation {
    static constexpr std::string_view type_name = "line_segment";

    std::string id;
    double x1;
    double y1;
    double x2;
    double y2;
    std::string line_color;
    double line_width;
    Timestamp created_at;
    Timestamp updated_at;
};

void to_json(json &output, const LineSegmentAnnotation &annotation) {
    output = json{{"id", annotation.id},
                  {"type", LineSegmentAnnotation::type_name},
                  {"x1", annotation.x1},
                  {"y1", annotation.y1},
                  {"x2", annotation.x2},
                  {"y2", annotation.y2},
                  {"line_color", annotation.line_color},
                  {"line_width", annotation.line_width},
                  {"created_at", annotation.created_at},
                  {"updated_at", annotation.updated_at}};
}

void from_json(const json &input, LineSegmentAnnotation &annotation) {
    annotation.id = input.value("id", std::string{});
    annotation.x1 = input.at("x1").get<double>();
    annotation.y1 = input.at("y1").get<double>();
    annotation.x2 = input.at("x2").get<double>();
    annotation.y2 = input.at("y2").get<double>();
    annotation.line_color = input.at("line_color").get<std::string>();
    annotation.line_width = input.at("line_width").get<double>();
    annotation.created_at = input.at("created_at").get<Timestamp>();
    annotation.updated_at = input.at("updated_at").get<Timestamp>();
}

struct FreehandAnnotation {
    static constexpr std::string_view type_name = "freehand";

    std::string id;
    std::vector<Point> points;
    std::string line_color;
    double line_width;
    Timestamp created_at;
    Timestamp updated_at;
};

void to_json(json &output, const FreehandAnnotation &annotation) {
    output = json{{"id", annotation.id},
                  {"type", FreehandAnnotation::type_name},
                  {"points", annotation.points},
                  {"line_color", annotation.line_color},
                  {"line_width", annotation.line_width},
                  {"created_at", annotation.created_at},
                  {"updated_at", annotation.updated_at}};
}

void from_json(const json &input, FreehandAnnotation &annotation) {
    annotation.id = input.value("id", std::string{});
    annotation.points = input.at("points").get<std::vector<Point>>();
    annotation.line_color = input.at("line_color").get<std::string>();
    annotation.line_width = input.at("line_width").get<double>();
    annotation.created_at = input.at("created_at").get<Timestamp>();
    annotation.updated_at = input.at("updated_at").get<Timestamp>();
}

struct PopupNoteAnnotation {
    static constexpr std::string_view type_name = "popup_note";

    std::string id;
    double x;
    double y;
    std::string text;
    Timestamp created_at;
    Timestamp updated_at;
};

void to_json(json &output, const PopupNoteAnnotation &annotation) {
    output = json{{"id", annotation.id},
                  {"type", PopupNoteAnnotation::type_name},
                  {"x", annotation.x},
                  {"y", annotation.y},
                  {"text", annotation.text},
                  {"created_at", annotation.created_at},
                  {"updated_at", annotation.updated_at}};
}

void from_json(const json &input, PopupNoteAnnotation &annotation) {
    annotation.id = input.value("id", std::string{});
    annotation.x = input.at("x").get<double>();
    annotation.y = input.at("y").get<double>();
    annotation.text = input.value("text", std::string{});
    annotation.created_at = input.at("created_at").get<Timestamp>();
    annotation.updated_at = input.at("updated_at").get<Timestamp>();
}

using ImageAnnotation = std::variant<RectangleAnnotation, EllipseAnnotation, LineSegmentAnnotation,
                                     FreehandAnnotation, PopupNoteAnnotation>;

void to_json(json &output, const ImageAnnotation &annotation) {
    std::visit([&output](const auto &value) { to_json(output, value); }, annotation);
}

void from_json(const json &input, ImageAnnotation &annotation) {
    const auto type = input.at("type").get<std::string>();
    if (type == RectangleAnnotation::type_name) {
        annotation = input.get<RectangleAnnotation>();
    } else if (type == EllipseAnnotation::type_name) {
        annotation = input.get<EllipseAnnotation>();
    } else if (type == LineSegmentAnnotation::type_name) {
        annotation = input.get<LineSegmentAnnotation>();
    } else if (type == FreehandAnnotation::type_name) {
        annotation = input.get<FreehandAnnotation>();
    } else if (type == PopupNoteAnnotation::type_name) {
        annotation = input.get<PopupNoteAnnotation>();
    } else {
        throw BadRequestError("Unknown image annotation type: " + type);
    }
}

const std::string &annotation_id(const ImageAnnotation &annotation) {
    return std::visit([](const auto &value) -> const std::string & { return value.id; },
                      annotation);
}

// ---------------------------------------------------------------------------
// Comments and sidecar documents
//
// Comments belong to a text file, raster image, or directory as a list without
// spans or coordinates. The in-memory types serialize to the exact JSON used
// in sidecar files, so there is one canonical shape everywhere.
// ---------------------------------------------------------------------------

struct Comment {
    std::string id;
    std::string text;
    Timestamp created_at;
    Timestamp updated_at;
};

void to_json(json &output, const Comment &comment) {
    output = json{{"id", comment.id},
                  {"text", comment.text},
                  {"created_at", comment.created_at},
                  {"updated_at", comment.updated_at}};
}

void from_json(const json &input, Comment &comment) {
    comment.id = input.value("id", std::string{});
    comment.text = input.at("text").get<std::string>();
    comment.created_at = input.at("created_at").get<Timestamp>();
    comment.updated_at = input.at("updated_at").get<Timestamp>();
}

struct TextAnnotationDocument {
    static constexpr std::string_view kind = "text";

    std::vector<TextAnnotation> annotations;
    std::vector<Comment> comments;
};

void to_json(json &output, const TextAnnotationDocument &document) {
    output = json{{"kind", TextAnnotationDocument::kind},
                  {"annotations", document.annotations},
                  {"comments", document.comments}};
}

void from_json(const json &input, TextAnnotationDocument &document) {
    if (input.at("kind").get<std::string>() != TextAnnotationDocument::kind) {
        throw BadRequestError("Expected a text annotation document");
    }
    if (!input.contains("annotations") && !input.contains("comments")) {
        throw BadRequestError("Text sidecar must contain annotations or comments");
    }
    document.annotations = input.contains("annotations")
                               ? input.at("annotations").get<std::vector<TextAnnotation>>()
                               : std::vector<TextAnnotation>{};
    document.comments = input.contains("comments")
                            ? input.at("comments").get<std::vector<Comment>>()
                            : std::vector<Comment>{};
}

struct ImageAnnotationDocument {
    static constexpr std::string_view kind = "image";

    std::vector<ImageAnnotation> annotations;
    std::vector<Comment> comments;
};

void to_json(json &output, const ImageAnnotationDocument &document) {
    output = json{{"kind", ImageAnnotationDocument::kind},
                  {"annotations", document.annotations},
                  {"comments", document.comments}};
}

void from_json(const json &input, ImageAnnotationDocument &document) {
    if (input.at("kind").get<std::string>() != ImageAnnotationDocument::kind) {
        throw BadRequestError("Expected an image annotation document");
    }
    if (!input.contains("annotations") && !input.contains("comments")) {
        throw BadRequestError("Image sidecar must contain annotations or comments");
    }
    document.annotations = input.contains("annotations")
                               ? input.at("annotations").get<std::vector<ImageAnnotation>>()
                               : std::vector<ImageAnnotation>{};
    document.comments = input.contains("comments")
                            ? input.at("comments").get<std::vector<Comment>>()
                            : std::vector<Comment>{};
}

struct DirectoryCommentDocument {
    static constexpr std::string_view kind = "directory";

    std::vector<Comment> comments;
};

void to_json(json &output, const DirectoryCommentDocument &document) {
    output = json{{"kind", DirectoryCommentDocument::kind}, {"comments", document.comments}};
}

void from_json(const json &input, DirectoryCommentDocument &document) {
    if (input.at("kind").get<std::string>() != DirectoryCommentDocument::kind) {
        throw BadRequestError("Expected a directory comment document");
    }
    document.comments = input.at("comments").get<std::vector<Comment>>();
}

using SidecarDocument =
    std::variant<TextAnnotationDocument, ImageAnnotationDocument, DirectoryCommentDocument>;

void to_json(json &output, const SidecarDocument &document) {
    std::visit([&output](const auto &value) { to_json(output, value); }, document);
}

bool sidecar_has_entries(const TextAnnotationDocument &document) {
    return !document.annotations.empty() || !document.comments.empty();
}

bool sidecar_has_entries(const ImageAnnotationDocument &document) {
    return !document.annotations.empty() || !document.comments.empty();
}

bool sidecar_has_entries(const DirectoryCommentDocument &document) {
    return !document.comments.empty();
}

json comments_response(std::string_view kind, const std::vector<Comment> &comments) {
    return json{{"kind", kind}, {"comments", comments}};
}

// ---------------------------------------------------------------------------
// Field validation
// ---------------------------------------------------------------------------

bool is_hex_color(std::string_view color) {
    if (color.size() != 7 && color.size() != 9)
        return false;
    if (color.front() != '#')
        return false;
    return std::ranges::all_of(color.substr(1), [](char character) {
        return std::isxdigit(static_cast<unsigned char>(character)) != 0;
    });
}

void require_non_negative(double value, std::string_view field) {
    if (!std::isfinite(value) || value < 0.0) {
        throw BadRequestError(std::format("{} must be a non-negative finite number", field));
    }
}

void require_strictly_positive(double value, std::string_view field) {
    if (!std::isfinite(value) || value <= 0.0) {
        throw BadRequestError(std::format("{} must be a positive finite number", field));
    }
}

void require_line_style(std::string_view color, double width) {
    if (!is_hex_color(color)) {
        throw BadRequestError("line_color must be #RRGGBB or #RRGGBBAA: " + std::string(color));
    }
    require_strictly_positive(width, "line_width");
}

void validate_annotation(const RectangleAnnotation &annotation) {
    require_non_negative(annotation.x, "x");
    require_non_negative(annotation.y, "y");
    require_strictly_positive(annotation.width, "width");
    require_strictly_positive(annotation.height, "height");
    require_line_style(annotation.line_color, annotation.line_width);
}

void validate_annotation(const EllipseAnnotation &annotation) {
    require_non_negative(annotation.cx, "cx");
    require_non_negative(annotation.cy, "cy");
    require_strictly_positive(annotation.rx, "rx");
    require_strictly_positive(annotation.ry, "ry");
    require_line_style(annotation.line_color, annotation.line_width);
}

void validate_annotation(const LineSegmentAnnotation &annotation) {
    require_non_negative(annotation.x1, "x1");
    require_non_negative(annotation.y1, "y1");
    require_non_negative(annotation.x2, "x2");
    require_non_negative(annotation.y2, "y2");
    if (annotation.x1 == annotation.x2 && annotation.y1 == annotation.y2) {
        throw BadRequestError("A line segment needs two distinct endpoints");
    }
    require_line_style(annotation.line_color, annotation.line_width);
}

void validate_annotation(const FreehandAnnotation &annotation) {
    if (annotation.points.size() < 2) {
        throw BadRequestError("A freehand stroke needs at least two points");
    }
    for (const auto &point : annotation.points) {
        require_non_negative(point.x, "points.x");
        require_non_negative(point.y, "points.y");
    }
    require_line_style(annotation.line_color, annotation.line_width);
}

void validate_annotation(const PopupNoteAnnotation &annotation) {
    require_non_negative(annotation.x, "x");
    require_non_negative(annotation.y, "y");
}

void validate_annotation(const ImageAnnotation &annotation) {
    std::visit([](const auto &value) { validate_annotation(value); }, annotation);
}

// --- payload readers ------------------------------------------------------

double require_number(const json &payload, std::string_view field) {
    const auto value = payload.at(std::string(field)).get<double>();
    if (!std::isfinite(value)) {
        throw BadRequestError(std::format("{} must be a finite number", field));
    }
    return value;
}

double require_coordinate(const json &payload, std::string_view field) {
    const auto value = require_number(payload, field);
    require_non_negative(value, field);
    return value;
}

double require_size(const json &payload, std::string_view field) {
    const auto value = require_number(payload, field);
    require_strictly_positive(value, field);
    return value;
}

std::string require_string(const json &payload, std::string_view field) {
    return payload.at(std::string(field)).get<std::string>();
}

std::string require_identifier(const json &payload) {
    auto id = payload.at("id").get<std::string>();
    if (id.empty())
        throw BadRequestError("id must not be empty");
    return id;
}

std::string require_line_color(const json &payload) {
    auto color = require_string(payload, "line_color");
    if (!is_hex_color(color)) {
        throw BadRequestError("line_color must be #RRGGBB or #RRGGBBAA: " + color);
    }
    return color;
}

double require_line_width(const json &payload) { return require_size(payload, "line_width"); }

std::vector<Point> require_points(const json &payload) {
    const auto &points = payload.at("points");
    if (!points.is_array() || points.size() < 2) {
        throw BadRequestError("points must be an array of at least two {x, y} objects");
    }
    std::vector<Point> result;
    result.reserve(points.size());
    for (const auto &entry : points) {
        Point point;
        point.x = entry.at("x").get<double>();
        point.y = entry.at("y").get<double>();
        require_non_negative(point.x, "points.x");
        require_non_negative(point.y, "points.y");
        result.push_back(point);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Text annotation mutations
//
// Overlapping highlights merge, and removing a range splits the survivors into
// fresh ids.
// ---------------------------------------------------------------------------

// Ids arrive from JavaScript as offsets inside the document; clamp them.
std::int64_t clamp_offset(const json &payload, std::string_view field, std::int64_t text_length) {
    const auto value = payload.at(std::string(field)).get<std::int64_t>();
    return std::clamp(value, std::int64_t{0}, text_length);
}

std::vector<TextAnnotation> add_text_annotation(std::vector<TextAnnotation> annotations,
                                                std::int64_t start, std::int64_t end,
                                                const std::string &comment) {
    if (start > end)
        std::swap(start, end);
    if (start == end)
        return annotations;

    std::vector<std::string> merged_comments;
    if (const auto trimmed = strip(comment); !trimmed.empty()) {
        merged_comments.emplace_back(trimmed);
    }

    std::vector<TextAnnotation> overlapping;
    std::vector<TextAnnotation> remaining;
    for (auto &annotation : annotations) {
        // Touching highlights merge too, hence ">" and "<" rather than ">=".
        if (annotation.end < start || annotation.start > end) {
            remaining.push_back(std::move(annotation));
        } else {
            overlapping.push_back(std::move(annotation));
        }
    }

    auto created_at = Timestamp::now();
    if (!overlapping.empty()) {
        for (const auto &annotation : overlapping) {
            start = std::min(start, annotation.start);
            end = std::max(end, annotation.end);
        }
        for (const auto &annotation : overlapping) {
            const auto text = strip(annotation.comment);
            if (text.empty())
                continue;
            if (std::ranges::find(merged_comments, text) == merged_comments.end()) {
                merged_comments.emplace_back(text);
            }
        }
        created_at = std::ranges::min(overlapping, {}, &TextAnnotation::created_at).created_at;
    }

    std::string joined_comment;
    for (const auto &part : merged_comments) {
        if (!joined_comment.empty())
            joined_comment += "\n\n";
        joined_comment += part;
    }

    TextAnnotation merged;
    merged.id = overlapping.empty() ? new_uuid() : overlapping.front().id;
    merged.start = start;
    merged.end = end;
    merged.comment = std::move(joined_comment);
    merged.created_at = created_at;
    merged.updated_at = Timestamp::now();
    remaining.push_back(std::move(merged));
    std::ranges::sort(remaining, {}, annotation_position);
    return remaining;
}

std::vector<TextAnnotation> remove_text_range(std::vector<TextAnnotation> annotations,
                                              std::int64_t start, std::int64_t end) {
    if (start > end)
        std::swap(start, end);
    if (start == end)
        return annotations;

    std::vector<TextAnnotation> updated;
    for (const auto &annotation : annotations) {
        if (annotation.end <= start || annotation.start >= end) {
            updated.push_back(annotation);
            continue;
        }
        if (annotation.start < start) {
            auto left = annotation;
            left.id = new_uuid();
            left.start = annotation.start;
            left.end = start;
            left.updated_at = Timestamp::now();
            updated.push_back(std::move(left));
        }
        if (annotation.end > end) {
            auto right = annotation;
            right.id = new_uuid();
            right.start = end;
            right.end = annotation.end;
            right.updated_at = Timestamp::now();
            updated.push_back(std::move(right));
        }
    }
    std::ranges::sort(updated, {}, annotation_position);
    return updated;
}

std::vector<TextAnnotation> update_text_comment(const std::vector<TextAnnotation> &annotations,
                                                const std::string &annotation_id,
                                                const std::string &comment) {
    bool found = false;
    std::vector<TextAnnotation> updated;
    updated.reserve(annotations.size());
    for (const auto &annotation : annotations) {
        if (annotation.id != annotation_id) {
            updated.push_back(annotation);
            continue;
        }
        found = true;
        auto changed = annotation;
        changed.comment = comment;
        changed.updated_at = Timestamp::now();
        updated.push_back(std::move(changed));
    }
    if (!found)
        throw BadRequestError("Unknown highlight id: " + annotation_id);
    return updated;
}

std::vector<TextAnnotation> remove_text_annotation(std::vector<TextAnnotation> annotations,
                                                   const std::string &annotation_id) {
    const auto before = annotations.size();
    std::erase_if(annotations,
                  [&](const TextAnnotation &annotation) { return annotation.id == annotation_id; });
    if (annotations.size() == before) {
        throw BadRequestError("Unknown highlight id: " + annotation_id);
    }
    return annotations;
}

// Drops ranges the text cannot hold and restores document order. Ids are minted
// by load_annotations, which saves them, so no id is born here.
std::vector<TextAnnotation> normalize_text_annotations(std::vector<TextAnnotation> annotations,
                                                       std::int64_t text_length) {
    std::erase_if(annotations, [text_length](const TextAnnotation &annotation) {
        return annotation.start < 0 || annotation.start >= annotation.end ||
               annotation.end > text_length;
    });
    std::ranges::sort(annotations, {}, annotation_position);
    return annotations;
}

// ---------------------------------------------------------------------------
// Image annotation mutations
// ---------------------------------------------------------------------------

template <class Annotation>
std::vector<ImageAnnotation> append_image_annotation(std::vector<ImageAnnotation> annotations,
                                                     Annotation annotation) {
    const auto created_at = Timestamp::now();
    if (annotation.id.empty())
        annotation.id = new_uuid();
    annotation.created_at = created_at;
    annotation.updated_at = created_at;
    validate_annotation(annotation);
    annotations.emplace_back(std::move(annotation));
    return annotations;
}

std::vector<ImageAnnotation> add_rectangle(std::vector<ImageAnnotation> annotations,
                                           const json &payload) {
    RectangleAnnotation annotation;
    annotation.x = require_coordinate(payload, "x");
    annotation.y = require_coordinate(payload, "y");
    annotation.width = require_size(payload, "width");
    annotation.height = require_size(payload, "height");
    annotation.line_color = require_line_color(payload);
    annotation.line_width = require_line_width(payload);
    return append_image_annotation(std::move(annotations), std::move(annotation));
}

std::vector<ImageAnnotation> add_ellipse(std::vector<ImageAnnotation> annotations,
                                         const json &payload) {
    EllipseAnnotation annotation;
    annotation.cx = require_coordinate(payload, "cx");
    annotation.cy = require_coordinate(payload, "cy");
    annotation.rx = require_size(payload, "rx");
    annotation.ry = require_size(payload, "ry");
    annotation.line_color = require_line_color(payload);
    annotation.line_width = require_line_width(payload);
    return append_image_annotation(std::move(annotations), std::move(annotation));
}

std::vector<ImageAnnotation> add_line_segment(std::vector<ImageAnnotation> annotations,
                                              const json &payload) {
    LineSegmentAnnotation annotation;
    annotation.x1 = require_coordinate(payload, "x1");
    annotation.y1 = require_coordinate(payload, "y1");
    annotation.x2 = require_coordinate(payload, "x2");
    annotation.y2 = require_coordinate(payload, "y2");
    annotation.line_color = require_line_color(payload);
    annotation.line_width = require_line_width(payload);
    return append_image_annotation(std::move(annotations), std::move(annotation));
}

std::vector<ImageAnnotation> add_freehand(std::vector<ImageAnnotation> annotations,
                                          const json &payload) {
    FreehandAnnotation annotation;
    annotation.points = require_points(payload);
    annotation.line_color = require_line_color(payload);
    annotation.line_width = require_line_width(payload);
    return append_image_annotation(std::move(annotations), std::move(annotation));
}

std::vector<ImageAnnotation> add_popup_note(std::vector<ImageAnnotation> annotations,
                                            const json &payload) {
    PopupNoteAnnotation annotation;
    annotation.x = require_coordinate(payload, "x");
    annotation.y = require_coordinate(payload, "y");
    annotation.text = require_string(payload, "text");
    return append_image_annotation(std::move(annotations), std::move(annotation));
}

std::vector<ImageAnnotation> update_popup_note(const std::vector<ImageAnnotation> &annotations,
                                               const json &payload) {
    const auto id = require_identifier(payload);
    const bool has_text = payload.contains("text");
    const bool has_x = payload.contains("x");
    const bool has_y = payload.contains("y");
    if (!has_text && !has_x && !has_y) {
        throw BadRequestError("update_popup_note needs text, x, or y");
    }
    const auto text = has_text ? payload.at("text").get<std::string>() : std::string{};
    const auto x = has_x ? require_coordinate(payload, "x") : 0.0;
    const auto y = has_y ? require_coordinate(payload, "y") : 0.0;

    std::vector<ImageAnnotation> updated;
    updated.reserve(annotations.size());
    bool found = false;
    for (const auto &annotation : annotations) {
        if (annotation_id(annotation) != id) {
            updated.push_back(annotation);
            continue;
        }
        const auto *note = std::get_if<PopupNoteAnnotation>(&annotation);
        if (note == nullptr) {
            throw BadRequestError("Annotation is not a popup note: " + id);
        }
        found = true;
        auto changed = *note;
        if (has_text)
            changed.text = text;
        if (has_x)
            changed.x = x;
        if (has_y)
            changed.y = y;
        changed.updated_at = Timestamp::now();
        validate_annotation(changed);
        updated.emplace_back(std::move(changed));
    }
    if (!found)
        throw BadRequestError("Unknown annotation id: " + id);
    return updated;
}

std::vector<ImageAnnotation> remove_image_annotation(std::vector<ImageAnnotation> annotations,
                                                     const json &payload) {
    const auto id = require_identifier(payload);
    const auto before = annotations.size();
    std::erase_if(annotations, [&](const ImageAnnotation &annotation) {
        return annotation_id(annotation) == id;
    });
    if (annotations.size() == before) {
        throw BadRequestError("Unknown annotation id: " + id);
    }
    return annotations;
}

// Sidecars can be hand-edited, so every stored annotation is validated before it
// is used. Ids are minted by load_annotations, which saves them.
std::vector<ImageAnnotation> normalize_image_annotations(std::vector<ImageAnnotation> annotations) {
    for (auto &annotation : annotations) {
        validate_annotation(annotation);
    }
    return annotations;
}

// ---------------------------------------------------------------------------
// Comment mutations
// ---------------------------------------------------------------------------

std::string require_comment_text(const json &payload) {
    auto text = require_string(payload, "text");
    if (strip(text).empty()) {
        throw BadRequestError("text must not be empty");
    }
    return text;
}

std::vector<Comment> add_comment(std::vector<Comment> &&comments, const json &payload) {
    const auto now = Timestamp::now();
    Comment comment{
        .id = new_uuid(),
        .text = require_comment_text(payload),
        .created_at = now,
        .updated_at = now,
    };
    comments.push_back(std::move(comment));
    return std::move(comments);
}

std::vector<Comment> update_comment_entry(const std::vector<Comment> &comments,
                                          const json &payload) {
    const auto id = require_identifier(payload);
    const auto text = require_comment_text(payload);
    bool found = false;
    std::vector<Comment> updated;
    updated.reserve(comments.size());
    for (const auto &comment : comments) {
        if (comment.id != id) {
            updated.push_back(comment);
            continue;
        }
        found = true;
        Comment changed{
            .id = comment.id,
            .text = text,
            .created_at = comment.created_at,
            .updated_at = Timestamp::now(),
        };
        updated.push_back(std::move(changed));
    }
    if (!found) {
        throw BadRequestError("Unknown comment id: " + id);
    }
    return updated;
}

std::vector<Comment> remove_comment_entry(std::vector<Comment> &&comments, const json &payload) {
    const auto id = require_identifier(payload);
    const auto before = comments.size();
    std::erase_if(comments, [&](const Comment &comment) { return comment.id == id; });
    if (comments.size() == before) {
        throw BadRequestError("Unknown comment id: " + id);
    }
    return std::move(comments);
}

std::vector<Comment> apply_comment_mutation(std::vector<Comment> &&comments, const json &payload) {
    const auto action = payload.value("action", std::string{"none"});
    if (action == "add") {
        return add_comment(std::move(comments), payload);
    }
    if (action == "update") {
        return update_comment_entry(comments, payload);
    }
    if (action == "remove_id") {
        return remove_comment_entry(std::move(comments), payload);
    }
    throw BadRequestError("Unsupported action for comments: " + action);
}

// ---------------------------------------------------------------------------
// Id stability
//
// Sidecars are hand-editable, so an entry may arrive without an id. An id minted
// while answering a request only exists in that response: the next request would
// mint a different one, and every update or remove_id would fail with an unknown
// id error. Minting is therefore always paired with a save, so the ids a client
// receives are the ids every later lookup compares against.
// ---------------------------------------------------------------------------

template <class Entry> [[nodiscard]] bool assign_missing_id(Entry &entry) {
    if (!entry.id.empty())
        return false;
    entry.id = new_uuid();
    return true;
}

[[nodiscard]] bool assign_missing_ids(std::vector<Comment> &comments) {
    bool minted = false;
    for (auto &comment : comments) {
        if (assign_missing_id(comment))
            minted = true;
    }
    return minted;
}

[[nodiscard]] bool assign_missing_ids(TextAnnotationDocument &document) {
    bool minted = false;
    for (auto &annotation : document.annotations) {
        if (assign_missing_id(annotation))
            minted = true;
    }
    if (assign_missing_ids(document.comments))
        minted = true;
    return minted;
}

[[nodiscard]] bool assign_missing_ids(ImageAnnotationDocument &document) {
    bool minted = false;
    for (auto &annotation : document.annotations) {
        std::visit(
            [&minted](auto &value) {
                if (assign_missing_id(value))
                    minted = true;
            },
            annotation);
    }
    if (assign_missing_ids(document.comments))
        minted = true;
    return minted;
}

[[nodiscard]] bool assign_missing_ids(DirectoryCommentDocument &document) {
    return assign_missing_ids(document.comments);
}

// ---------------------------------------------------------------------------
// Sidecar persistence
//
// One owner for "<source>.json" and "<dir>/.txthighlight.json": reading and
// atomic replacement. Merely reading a file or directory never creates a
// sidecar; only a mutation (or minting a missing id) writes one.
// ---------------------------------------------------------------------------

constexpr std::string_view sidecar_suffix = ".json";
constexpr std::string_view directory_sidecar_name = ".txthighlight.json";

class SidecarFile {
public:
    SidecarFile(const Storage &storage, fs::path &&metadata_path)
        : storage_(storage), metadata_path_(std::move(metadata_path)) {}

    SidecarFile(const SidecarFile &) = delete;
    SidecarFile &operator=(const SidecarFile &) = delete;
    SidecarFile(SidecarFile &&) = default;
    SidecarFile &operator=(SidecarFile &&) = delete;
    ~SidecarFile() = default;

    [[nodiscard]] static SidecarFile for_file(const Storage &storage,
                                              const fs::path &source_path) {
        return SidecarFile(storage, fs::path(source_path.string().append(sidecar_suffix)));
    }

    [[nodiscard]] static SidecarFile for_directory(const Storage &storage,
                                                   const fs::path &directory_path) {
        return SidecarFile(storage, directory_path / directory_sidecar_name);
    }

    template <class Document> [[nodiscard]] Document load_as() const {
        const auto info = storage_.stat(metadata_path_);
        if (!fs::exists(info.status))
            return Document{};

        json document;
        try {
            document = json::parse(read_file(storage_, metadata_path_, info.size));
        } catch (const json::exception &) {
            throw BadRequestError("Invalid JSON in sidecar: " + metadata_path_.string());
        }
        if (!document.is_object()) {
            throw BadRequestError(std::format(
                R"(Sidecar must be a JSON object with {{"kind": "{}"}}: {})", Document::kind,
                metadata_path_.string()));
        }
        try {
            return document.get<Document>();
        } catch (const BadRequestError &) {
            throw;
        } catch (const json::exception &error) {
            throw BadRequestError(std::format("Invalid sidecar {}: {}", metadata_path_.string(),
                                              json_message(error)));
        }
    }

    void save(const SidecarDocument &document) const {
        const auto existing = storage_.status(metadata_path_);
        write_file_atomically(storage_, metadata_path_, json(document).dump(2) + "\n",
                              existing.permissions());
    }

private:
    const Storage &storage_;
    fs::path metadata_path_;
};

struct TextCommentTarget {
    fs::path path;
    std::int64_t text_length;
};

struct ImageCommentTarget {
    fs::path path;
};

struct DirectoryCommentTarget {
    fs::path path;
};

using CommentTarget =
    std::variant<TextCommentTarget, ImageCommentTarget, DirectoryCommentTarget>;

// ---------------------------------------------------------------------------
// AppState
// ---------------------------------------------------------------------------

class AppState {
public:
    AppState(const Storage &storage, const fs::path &root_path, bool sidecar_writable)
        : storage_(storage), mutex_(), root_path_(root_path), sidecar_writable_(sidecar_writable),
          memory_documents_() {}

    AppState(const AppState &) = delete;
    AppState &operator=(const AppState &) = delete;
    AppState(AppState &&) = delete;
    AppState &operator=(AppState &&) = delete;
    ~AppState() = default;

    [[nodiscard]] const Storage &storage() const noexcept { return storage_; }

    [[nodiscard]] const fs::path &root_path() const noexcept { return root_path_; }

    [[nodiscard]] bool sidecar_writable() const noexcept { return sidecar_writable_; }

    [[nodiscard]] bool has_memory_annotations(const fs::path &source_path) const {
        if (sidecar_writable_)
            return false;

        const std::scoped_lock lock(mutex_);
        const auto found = memory_documents_.find(source_path.string());
        return found != memory_documents_.end() &&
               std::visit([](const auto &document) { return sidecar_has_entries(document); },
                          found->second);
    }

    [[nodiscard]] std::optional<fs::path>
    filesystem_path(const std::vector<std::string> &components) const {
        fs::path candidate = root_path_;
        for (const auto &component : components)
            candidate /= component;
        return storage_.canonical(candidate);
    }

    [[nodiscard]] std::optional<fs::path>
    filesystem_path_from_uri_path(std::string_view uri_path) const {
        const auto components = uri_path_components(uri_path);
        return components ? filesystem_path(*components) : std::nullopt;
    }

    [[nodiscard]] json text_payload(const std::string_view &uri_path) const {
        const auto text_path = require_existing_file(uri_path);
        const std::scoped_lock lock(mutex_);
        const auto document = load_document(storage_, text_path);
        const auto *text = std::get_if<TextDocument>(&document);
        if (text == nullptr) {
            throw BadRequestError("Not a UTF-8 text file: " + text_path.string());
        }
        return json(*text);
    }

    [[nodiscard]] json replace_text(const std::string_view &uri_path, const json &payload) {
        auto updated = payload.get<TextDocument>();
        if (!utf8::is_valid(updated.text.begin(), updated.text.end())) {
            throw BadRequestError("Text must be valid UTF-8");
        }
        if (sniff_raster_format(updated.text)) {
            throw BadRequestError("Text content cannot start with a raster image header");
        }

        const auto text_path = require_existing_file(uri_path);
        const std::scoped_lock lock(mutex_);
        const auto current = load_document(storage_, text_path);
        const auto *current_text = std::get_if<TextDocument>(&current);
        if (current_text == nullptr) {
            throw BadRequestError("Not a UTF-8 text file: " + text_path.string());
        }

        const auto sidecar = SidecarFile::for_file(storage_, text_path);
        auto sidecar_document = read_sidecar<TextAnnotationDocument>(text_path, sidecar);
        const auto active_annotations = normalize_text_annotations(
            sidecar_document.annotations, codepoint_length(current_text->text));
        if (!active_annotations.empty()) {
            throw HttpError(http_conflict, "Cannot edit a text file that has annotations");
        }

        const auto existing = storage_.status(text_path);
        write_file_atomically(storage_, text_path, updated.text, existing.permissions());

        if (!sidecar_document.annotations.empty()) {
            sidecar_document.annotations.clear();
            write_sidecar(text_path, sidecar, std::move(sidecar_document));
        }

        return json(updated);
    }

    [[nodiscard]] json text_annotations_payload(std::string_view uri_path) {
        const auto text_path = require_existing_file(uri_path);
        std::scoped_lock lock(mutex_);
        const auto document = load_document(storage_, text_path);
        const auto *text = std::get_if<TextDocument>(&document);
        if (text == nullptr) {
            throw BadRequestError("Not a UTF-8 text file: " + text_path.string());
        }

        auto annotations = load_file_sidecar<TextAnnotationDocument>(text_path);
        annotations.annotations = normalize_text_annotations(std::move(annotations.annotations),
                                                             codepoint_length(text->text));
        return json(annotations);
    }

    [[nodiscard]] json image_annotations_payload(std::string_view uri_path) {
        const auto image_path = require_existing_file(uri_path);
        require_raster_image(image_path);

        std::scoped_lock lock(mutex_);
        auto document = load_file_sidecar<ImageAnnotationDocument>(image_path);
        document.annotations = normalize_image_annotations(std::move(document.annotations));
        return json(document);
    }

    [[nodiscard]] json comments_payload(std::string_view uri_path) {
        const auto target = resolve_comment_target(uri_path);
        std::scoped_lock lock(mutex_);
        return std::visit(
            [this](const auto &resolved) -> json { return read_target_comments(resolved); },
            target);
    }

    [[nodiscard]] json mutate_text(std::string_view uri_path, const json &payload) {
        const auto text_path = require_existing_file(uri_path);
        std::scoped_lock lock(mutex_);
        const auto loaded = load_document(storage_, text_path);
        const auto *text = std::get_if<TextDocument>(&loaded);
        if (text == nullptr) {
            throw BadRequestError("Not a UTF-8 text file: " + text_path.string());
        }
        const auto text_length = codepoint_length(text->text);

        auto document = load_file_sidecar<TextAnnotationDocument>(text_path);
        auto annotations = normalize_text_annotations(std::move(document.annotations), text_length);

        const auto action = payload.value("action", std::string{"none"});
        if (action == "add") {
            annotations = add_text_annotation(
                std::move(annotations), clamp_offset(payload, "start", text_length),
                clamp_offset(payload, "end", text_length), payload.value("comment", std::string{}));
        } else if (action == "remove_range") {
            annotations = remove_text_range(std::move(annotations),
                                            clamp_offset(payload, "start", text_length),
                                            clamp_offset(payload, "end", text_length));
        } else if (action == "update_comment") {
            annotations = update_text_comment(annotations, require_identifier(payload),
                                              payload.value("comment", std::string{}));
        } else if (action == "remove_id") {
            annotations =
                remove_text_annotation(std::move(annotations), require_identifier(payload));
        } else {
            throw BadRequestError("Unsupported action for text annotations: " + action);
        }

        std::ranges::sort(annotations, {}, annotation_position);
        document.annotations = std::move(annotations);
        const auto response = json(document);
        write_file_sidecar(text_path, std::move(document));
        return response;
    }

    [[nodiscard]] json mutate_image(std::string_view uri_path, const json &payload) {
        const auto image_path = require_existing_file(uri_path);
        require_raster_image(image_path);

        std::scoped_lock lock(mutex_);
        auto document = load_file_sidecar<ImageAnnotationDocument>(image_path);
        auto annotations = normalize_image_annotations(std::move(document.annotations));

        const auto action = payload.value("action", std::string{"none"});
        if (action == "add_rectangle") {
            annotations = add_rectangle(std::move(annotations), payload);
        } else if (action == "add_ellipse") {
            annotations = add_ellipse(std::move(annotations), payload);
        } else if (action == "add_line_segment") {
            annotations = add_line_segment(std::move(annotations), payload);
        } else if (action == "add_freehand") {
            annotations = add_freehand(std::move(annotations), payload);
        } else if (action == "add_popup_note") {
            annotations = add_popup_note(std::move(annotations), payload);
        } else if (action == "update_popup_note") {
            annotations = update_popup_note(annotations, payload);
        } else if (action == "remove_id") {
            annotations = remove_image_annotation(std::move(annotations), payload);
        } else {
            throw BadRequestError("Unsupported action for image annotations: " + action);
        }

        document.annotations = std::move(annotations);
        const auto response = json(document);
        write_file_sidecar(image_path, std::move(document));
        return response;
    }

    [[nodiscard]] json mutate_comments(std::string_view uri_path, const json &payload) {
        const auto target = resolve_comment_target(uri_path);
        std::scoped_lock lock(mutex_);
        return std::visit(
            [this, &payload](const auto &resolved) -> json {
                return mutate_target_comments(resolved, payload);
            },
            target);
    }

    // Resolves a URI path to an existing file, or throws the right error.
    [[nodiscard]] fs::path require_existing_file(std::string_view uri_path) const {
        const auto resolved = filesystem_path_from_uri_path(uri_path);
        const auto status =
            resolved ? storage_.status(*resolved) : fs::file_status(fs::file_type::not_found);
        if (!fs::exists(status)) {
            throw RequestNotFoundError("File not found: " + std::string(uri_path));
        }
        if (!fs::is_regular_file(status)) {
            throw BadRequestError("Path is not a regular file: " + std::string(uri_path));
        }
        return *resolved;
    }

private:
    void require_raster_image(const fs::path &path) const {
        const auto document = load_document(storage_, path);
        if (!std::holds_alternative<RasterImageDocument>(document)) {
            throw BadRequestError(
                std::format("Not a {} image: {}", supported_raster_formats(), path.string()));
        }
    }

    [[nodiscard]] CommentTarget resolve_comment_target(std::string_view uri_path) const {
        const auto resolved = filesystem_path_from_uri_path(uri_path);
        const auto status =
            resolved ? storage_.status(*resolved) : fs::file_status(fs::file_type::not_found);
        if (!fs::exists(status)) {
            throw RequestNotFoundError("Path not found: " + std::string(uri_path));
        }
        if (fs::is_directory(status)) {
            return DirectoryCommentTarget{*resolved};
        }
        if (!fs::is_regular_file(status)) {
            throw BadRequestError("Path must be a regular file or directory: " +
                                  std::string(uri_path));
        }
        const auto loaded = load_document(storage_, *resolved);
        if (const auto *text = std::get_if<TextDocument>(&loaded)) {
            return TextCommentTarget{*resolved, codepoint_length(text->text)};
        }
        return ImageCommentTarget{*resolved};
    }

    [[nodiscard]] json read_target_comments(const TextCommentTarget &target) {
        auto document = load_file_sidecar<TextAnnotationDocument>(target.path);
        document.annotations =
            normalize_text_annotations(std::move(document.annotations), target.text_length);
        return comments_response(TextAnnotationDocument::kind, document.comments);
    }

    [[nodiscard]] json read_target_comments(const ImageCommentTarget &target) {
        auto document = load_file_sidecar<ImageAnnotationDocument>(target.path);
        document.annotations = normalize_image_annotations(std::move(document.annotations));
        return comments_response(ImageAnnotationDocument::kind, document.comments);
    }

    [[nodiscard]] json read_target_comments(const DirectoryCommentTarget &target) {
        const auto document = load_directory_sidecar(target.path);
        return json(document);
    }

    [[nodiscard]] json mutate_target_comments(const TextCommentTarget &target,
                                              const json &payload) {
        auto document = load_file_sidecar<TextAnnotationDocument>(target.path);
        document.annotations =
            normalize_text_annotations(std::move(document.annotations), target.text_length);
        document.comments = apply_comment_mutation(std::move(document.comments), payload);
        const auto response = comments_response(TextAnnotationDocument::kind, document.comments);
        write_file_sidecar(target.path, std::move(document));
        return response;
    }

    [[nodiscard]] json mutate_target_comments(const ImageCommentTarget &target,
                                              const json &payload) {
        auto document = load_file_sidecar<ImageAnnotationDocument>(target.path);
        document.annotations = normalize_image_annotations(std::move(document.annotations));
        document.comments = apply_comment_mutation(std::move(document.comments), payload);
        const auto response = comments_response(ImageAnnotationDocument::kind, document.comments);
        write_file_sidecar(target.path, std::move(document));
        return response;
    }

    [[nodiscard]] json mutate_target_comments(const DirectoryCommentTarget &target,
                                              const json &payload) {
        auto document = load_directory_sidecar(target.path);
        document.comments = apply_comment_mutation(std::move(document.comments), payload);
        const auto response = json(document);
        write_directory_sidecar(target.path, std::move(document));
        return response;
    }

    template <class Document>
    [[nodiscard]] Document read_sidecar(const fs::path &target_path,
                                        const SidecarFile &sidecar) const {
        if (sidecar_writable_)
            return sidecar.template load_as<Document>();

        // Sidecars stay readable with --no-sidecar: an existing one seeds the
        // in-memory state. After the first mutation, memory is authoritative so
        // the run sees its own edits rather than the stale sidecar.
        const auto found = memory_documents_.find(target_path.string());
        if (found == memory_documents_.end()) {
            return sidecar.template load_as<Document>();
        }
        if (!std::holds_alternative<Document>(found->second)) {
            throw BadRequestError("Sidecar data for this path has a different kind: " +
                                  target_path.string());
        }
        return std::get<Document>(found->second);
    }

    template <class Document>
    void write_sidecar(const fs::path &target_path, const SidecarFile &sidecar,
                       Document &&document) {
        if (sidecar_writable_) {
            sidecar.save(SidecarDocument{std::forward<Document>(document)});
            return;
        }
        memory_documents_[target_path.string()] = SidecarDocument{std::forward<Document>(document)};
    }

    // Reads a sidecar and saves it straight back when ids had to be minted, so
    // the ids returned to a client are the ids later mutations look up. A read
    // of an already-identified sidecar writes nothing.
    template <class Document>
    [[nodiscard]] Document load_sidecar(const fs::path &target_path, const SidecarFile &sidecar) {
        auto document = read_sidecar<Document>(target_path, sidecar);
        if (assign_missing_ids(document))
            write_sidecar(target_path, sidecar, Document{document});
        return document;
    }

    template <class Document>
    [[nodiscard]] Document load_file_sidecar(const fs::path &source_path) {
        return load_sidecar<Document>(source_path, SidecarFile::for_file(storage_, source_path));
    }

    template <class Document>
    void write_file_sidecar(const fs::path &source_path, Document &&document) {
        write_sidecar(source_path, SidecarFile::for_file(storage_, source_path),
                      std::forward<Document>(document));
    }

    [[nodiscard]] DirectoryCommentDocument load_directory_sidecar(const fs::path &directory_path) {
        return load_sidecar<DirectoryCommentDocument>(
            directory_path, SidecarFile::for_directory(storage_, directory_path));
    }

    void write_directory_sidecar(const fs::path &directory_path,
                                 DirectoryCommentDocument &&document) {
        write_sidecar(directory_path, SidecarFile::for_directory(storage_, directory_path),
                      std::move(document));
    }

    const Storage &storage_;
    mutable std::mutex mutex_;
    fs::path root_path_;
    bool sidecar_writable_;
    std::map<std::string, SidecarDocument> memory_documents_;
};

// ---------------------------------------------------------------------------
// Responses
// ---------------------------------------------------------------------------

void send_json(httplib::Response &response, const json &payload, int status = http_ok) {
    response.status = status;
    response.set_header("Cache-Control", "no-store");
    response.set_content(payload.dump(), "application/json; charset=utf-8");
}

void send_error_json(httplib::Response &response, const std::string &message, int status) {
    send_json(response, json{{"error", message}}, status);
}

void send_html(httplib::Response &response, std::string body, int status = http_ok) {
    response.status = status;
    response.set_content(std::move(body), "text/html; charset=utf-8");
}

// Recorded on a response so the post-routing handler can describe the whole
// representation in a 416 Content-Range ("bytes */<size>").
struct DownloadSize {
    std::size_t bytes;
};

// The original file is streamed, never read into memory. Leaving the response
// status unset lets cpp-httplib answer a valid Range request with 206 and feed
// the provider the requested offsets; a file too short for the range becomes a
// 416.
void send_file(const Storage &storage, httplib::Response &response, const fs::path &path,
               const std::optional<std::uint64_t> &known_size) {
    auto file = storage.open_read(path);
    const auto file_size = known_size ? *known_size : file.size();
    const auto content_type =
        httplib::detail::find_content_type(path.string(), {}, "application/octet-stream");
    response.set_header("Accept-Ranges", "bytes");
    response.user_data.set("download-size", DownloadSize{static_cast<std::size_t>(file_size)});

    if (file_size == 0) {
        // A zero-length provider needs an explicit end marker; a plain empty
        // body is the simpler representation of an empty file.
        response.set_content(std::string{}, content_type);
        return;
    }

    auto stream = std::make_shared<OpenFile>(std::move(file));
    auto buffer = std::make_shared<std::vector<char>>(
        static_cast<std::size_t>(std::min<std::uint64_t>(file_size, download_chunk_bytes)));
    response.set_content_provider(
        static_cast<std::size_t>(file_size), content_type,
        [stream, buffer](std::size_t offset, std::size_t length, httplib::DataSink &sink) {
            try {
                const auto chunk = std::min(length, buffer->size());
                const auto count = stream->read(offset, std::span<char>(buffer->data(), chunk));
                return count > 0 && sink.write(buffer->data(), count);
            } catch (const std::exception &error) {
                std::cerr << "Cannot stream file: " << error.what() << '\n';
                return false;
            }
        });
}

// Runs a handler, turning any escaping error into the right JSON error body.
template <class Handler> void respond(httplib::Response &response, Handler &&handler) {
    try {
        handler();
    } catch (const HttpError &error) {
        send_error_json(response, error.what(), error.status());
    } catch (const json::exception &error) {
        send_error_json(response, std::string(json_message(error)), http_bad_request);
    } catch (const std::exception &error) {
        send_error_json(response, error.what(), http_internal_server_error);
    }
}

// ---------------------------------------------------------------------------
// Streaming uploads
// ---------------------------------------------------------------------------

// An uploaded filename may arrive with a client-side directory attached (some
// browsers send the full path). Keep only the last component and refuse the
// names that could still escape the upload directory.
std::optional<std::string> sanitized_upload_name(std::string_view filename) {
    std::string normalized(filename);
    std::ranges::replace(normalized, '\\', '/');
    if (const auto slash = normalized.rfind('/'); slash != std::string::npos) {
        normalized.erase(0, slash + 1);
    }
    if (normalized.empty() || normalized == "." || normalized == "..")
        return std::nullopt;
    if (normalized.find('\0') != std::string::npos)
        return std::nullopt;
    return normalized;
}

// Receives the events of one multipart/form-data request. Only the current
// UploadPart and the multipart parser's boundary window are ever in memory.
class UploadWriter {
public:
    UploadWriter(const Storage &storage, const fs::path &directory)
        : storage_(storage), directory_(directory), current_part_(), uploaded_count_(0) {}

    UploadWriter(const UploadWriter &) = delete;
    UploadWriter &operator=(const UploadWriter &) = delete;
    UploadWriter(UploadWriter &&) = delete;
    UploadWriter &operator=(UploadWriter &&) = delete;
    ~UploadWriter() = default;

    bool begin_part(const httplib::FormData &part) {
        finish_part();
        if (part.filename.empty()) {
            // A non-file form field has no filename; an empty file input sends
            // filename="". Neither names a file, so both are consumed and
            // ignored rather than rejected.
            return true;
        }

        const auto name = sanitized_upload_name(part.filename);
        if (!name)
            throw BadRequestError("Invalid upload filename: " + part.filename);

        const auto destination = directory_ / *name;
        if (fs::is_directory(storage_.status(destination))) {
            throw BadRequestError("Cannot overwrite a directory: " + *name);
        }

        current_part_.emplace(storage_, destination);
        return true;
    }

    bool write_part(const char *data, std::size_t length) {
        if (current_part_)
            current_part_->write(std::string_view(data, length));
        return true;
    }

    void finish_part() {
        if (!current_part_)
            return;
        current_part_->commit();
        current_part_.reset();
        ++uploaded_count_;
    }

    [[nodiscard]] std::int64_t uploaded_count() const noexcept { return uploaded_count_; }

private:
    const Storage &storage_;
    fs::path directory_;
    std::optional<TemporaryFile> current_part_;
    std::int64_t uploaded_count_;
};

// ---------------------------------------------------------------------------
// Directory listing
// ---------------------------------------------------------------------------

// The path can differ from the displayed name when an entry is a symlink.
struct ListingEntry {
    std::string name;
    fs::path path;
    fs::file_status status;
};

std::vector<ListingEntry> listing_entries(const Storage &storage, const fs::path &directory) {
    std::vector<ListingEntry> entries;
    for (const auto &entry : storage.list(directory)) {
        const auto name = entry.name.string();
        if (name.starts_with(temporary_file_prefix))
            continue;
        auto path = directory / entry.name;
        auto status = entry.status;
        if (fs::is_symlink(status)) {
            // A dangling or unreadable symlink can still appear in the listing.
            try {
                if (const auto resolved = storage.canonical(path)) {
                    status = storage.status(*resolved);
                    path = *resolved;
                }
            } catch (const std::exception &) {
                // Accessing the link itself will report the underlying error.
            }
        }
        entries.push_back({name, std::move(path), status});
    }

    std::ranges::stable_sort(entries, [](const ListingEntry &left, const ListingEntry &right) {
        const auto left_is_directory = fs::is_directory(left.status);
        const auto right_is_directory = fs::is_directory(right.status);
        if (left_is_directory != right_is_directory)
            return left_is_directory;
        return ascii_lower(left.name) < ascii_lower(right.name);
    });
    return entries;
}

bool has_raster_extension(const std::string &entry_name) {
    const auto extension = ascii_lower(fs::path(entry_name).extension().string());
    return extension == ".png" || extension == ".jpg" || extension == ".jpeg" ||
           extension == ".webp" || extension == ".gif";
}

bool has_text_extension(const std::string &entry_name) {
    static const std::set<std::string_view> extensions{
        "txt", "text", "md",   "rst",  "log", "csv", "tsv", "json", "jsonl", "ini",
        "cfg", "conf", "toml", "yaml", "yml", "xml", "htm", "html", "xhtml", "svg",
        "css", "py",   "js",   "mjs",  "ts",  "tsx", "jsx", "c",    "cc",    "cpp",
        "h",   "hpp",  "java", "go",   "rs",  "sh",  "bat", "ps1",  "sql",
    };
    const auto dot = entry_name.rfind('.');
    return dot == std::string::npos || extensions.contains(ascii_lower(entry_name.substr(dot + 1)));
}

struct EntryBadge {
    std::string css_class;
    std::string text;
};

void replace_marker(std::string &text, std::string_view marker, std::string_view value) {
    if (const auto position = text.find(marker); position != std::string::npos) {
        text.replace(position, marker.size(), value);
    }
}

std::string render_sidecar_note(bool sidecar_writable) {
    return sidecar_writable
               ? "Sidecars are enabled: annotations and comments are saved in "
                 "<code>&lt;file&gt;.json</code> next to each source file and "
                 "<code>&lt;dir&gt;/.txthighlight.json</code> inside each directory, "
                 "leaving source files untouched by annotations."
               : "<strong>Sidecars are read-only (<code>--no-sidecar</code>):</strong> "
                 "existing sidecar <code>.json</code> files are loaded, but new annotations "
                 "and comments are kept in memory only and disappear when this server stops. "
                 "No sidecar file is written.";
}

std::string render_api_docs(std::string_view docs, bool sidecar_writable) {
    std::string rendered(docs);
    replace_marker(rendered, "<!-- SIDECAR_MODE -->", render_sidecar_note(sidecar_writable));
    return rendered;
}

std::string render_comments_section(std::string_view path_source) {
    std::string rendered(assets::comments_section);
    replace_marker(rendered, "<!-- COMMENTS_PATH_SOURCE -->", path_source);
    return rendered;
}

std::string render_text_page(bool sidecar_writable) {
    std::string page(assets::text_page);
    replace_marker(page, "/* API_DOCS_STYLE */", assets::api_docs_style);
    replace_marker(page, "/* COMMENTS_STYLE */", assets::comments_style);
    replace_marker(page, "<!-- COMMENTS_SECTION -->", render_comments_section("query"));
    replace_marker(page, "<!-- API_DOCS -->",
                   render_api_docs(assets::text_api_docs, sidecar_writable));
    replace_marker(page, "<!-- COMMENTS_SCRIPT -->", assets::comments_script);
    return page;
}

std::string render_image_page(bool sidecar_writable) {
    std::string page(assets::image_page);
    replace_marker(page, "/* API_DOCS_STYLE */", assets::api_docs_style);
    replace_marker(page, "/* COMMENTS_STYLE */", assets::comments_style);
    replace_marker(page, "<!-- COMMENTS_SECTION -->", render_comments_section("query"));
    replace_marker(page, "<!-- API_DOCS -->",
                   render_api_docs(assets::image_api_docs, sidecar_writable));
    replace_marker(page, "<!-- COMMENTS_SCRIPT -->", assets::comments_script);
    return page;
}

std::string render_directory_listing(AppState &state, std::string_view raw_uri_path,
                                     const fs::path &filesystem_path) {
    const auto components = uri_path_components(raw_uri_path).value();
    const std::string display_path = raw_uri_path.empty() ? "/" : std::string(raw_uri_path);
    const auto &root_path = state.root_path();

    std::string rows;

    if (!components.empty()) {
        const std::vector<std::string> parent(components.begin(), components.end() - 1);
        rows += std::format("<li><div class='entry'><a href='{}' class='name'>../</a>"
                            "<span class='badge badge-dir'>up</span></div></li>\n",
                            uri_path_from_components(parent, true));
    }

    const auto entries = listing_entries(state.storage(), filesystem_path);
    std::set<std::string_view> file_names;
    for (const auto &entry : entries) {
        if (fs::is_regular_file(entry.status))
            file_names.insert(entry.name);
    }

    for (const auto &entry : entries) {
        const auto &entry_name = entry.name;
        const auto is_directory = fs::is_directory(entry.status);
        const auto is_file = fs::is_regular_file(entry.status);

        auto entry_components = components;
        entry_components.push_back(entry_name);
        const auto href = uri_path_from_components(entry_components, is_directory);
        const auto annotate_href = std::format("/annotate?path={}", percent_encode(href));

        const auto is_sidecar =
            is_file &&
            (entry_name == directory_sidecar_name ||
             (entry_name.ends_with(sidecar_suffix) &&
              file_names.contains(std::string_view(entry_name)
                                      .substr(0, entry_name.size() - sidecar_suffix.size()))));
        // Annotation storage follows the source's resolved path when it is a symlink.
        const auto has_sidecar =
            is_file && entry.path.parent_path() == filesystem_path &&
            file_names.contains(entry.path.filename().string().append(sidecar_suffix));

        EntryBadge badge;
        if (is_directory) {
            badge = {"badge-dir", "directory"};
        } else if (is_sidecar) {
            badge = {"badge-sidecar", "sidecar"};
        } else if (is_file && state.has_memory_annotations(entry.path)) {
            badge = {"badge-annotated", "annotations in memory"};
        } else if (has_sidecar) {
            badge = {"badge-annotated", "has sidecar"};
        } else if (is_file && has_raster_extension(entry_name)) {
            badge = {"badge-image", "image · annotate"};
        } else if (is_file && has_text_extension(entry_name)) {
            badge = {"badge-text", "annotate"};
        } else {
            badge = {"badge-file", "file"};
        }

        const auto row_href = is_directory ? href : annotate_href;
        const auto open_link = is_directory
                                   ? std::string{}
                                   : std::format("<a class='file-action' href='{}'>Open</a>", href);
        rows += std::format("<li><div class='entry'><a href='{}' class='name'>{}</a> "
                            "<span class='badge {}'>{}</span>{}</div></li>\n",
                            row_href, html_escape(entry_name + (is_directory ? "/" : "")),
                            badge.css_class, html_escape(badge.text), open_link);
    }

    return std::format(assets::directory_page, html_escape(display_path),
                       html_escape(root_path.string()), rows,
                       render_api_docs(assets::directory_api_docs, state.sidecar_writable()),
                       assets::api_docs_style, assets::comments_style,
                       render_comments_section("pathname"), assets::comments_script);
}

std::string render_error_page(std::string_view title, std::string_view message) {
    return std::format(assets::error_page, html_escape(title), html_escape(message));
}

// ---------------------------------------------------------------------------
// HTTP handlers
// ---------------------------------------------------------------------------

void handle_annotation_view(AppState &state, const std::string &document_path,
                            httplib::Response &response) {
    const auto filesystem_path = state.require_existing_file(document_path);

    std::optional<LoadedDocument> document;
    try {
        document = load_document(state.storage(), filesystem_path);
    } catch (const UnsupportedFileError &unsupported) {
        send_html(response, render_error_page("Cannot annotate this file", unsupported.what()),
                  http_bad_request);
        return;
    }

    const auto is_image = std::holds_alternative<RasterImageDocument>(*document);
    send_html(response, is_image ? render_image_page(state.sidecar_writable())
                                 : render_text_page(state.sidecar_writable()));
}

void handle_get(AppState &state, const httplib::Request &request, httplib::Response &response) {
    const auto target = split_request_target(request.target);
    respond(response, [&] {
        if (target.path == text_route) {
            const auto document_path = first_query_value(target.query, "path").value_or("/");
            send_json(response, state.text_payload(document_path));
            return;
        }

        if (target.path == text_annotations_route) {
            const auto document_path = first_query_value(target.query, "path").value_or("/");
            send_json(response, state.text_annotations_payload(document_path));
            return;
        }

        if (target.path == image_annotations_route) {
            const auto document_path = first_query_value(target.query, "path").value_or("/");
            send_json(response, state.image_annotations_payload(document_path));
            return;
        }

        if (target.path == comments_route) {
            const auto document_path = first_query_value(target.query, "path").value_or("/");
            send_json(response, state.comments_payload(document_path));
            return;
        }

        if (target.path == annotate_route) {
            handle_annotation_view(state, first_query_value(target.query, "path").value_or("/"),
                                   response);
            return;
        }

        const auto filesystem_path = state.filesystem_path_from_uri_path(target.path);
        const auto &storage = state.storage();
        const auto info =
            filesystem_path ? storage.stat(*filesystem_path)
                            : FileInfo{fs::file_status(fs::file_type::not_found), std::nullopt};
        if (!fs::exists(info.status))
            throw RequestNotFoundError("Not found");
        if (fs::is_directory(info.status)) {
            send_html(response, render_directory_listing(state, target.path, *filesystem_path));
            return;
        }
        if (!fs::is_regular_file(info.status))
            throw BadRequestError("Path is not a regular file");

        send_file(storage, response, *filesystem_path, info.size);
    });
}

std::string read_annotation_body(const httplib::ContentReader &content_reader) {
    std::string body;
    const bool read_ok = content_reader([&body](const char *data, std::size_t length) {
        if (body.size() > max_json_body_bytes || length > max_json_body_bytes - body.size()) {
            throw BadRequestError("Annotation request body is too large");
        }
        body.append(data, length);
        return true;
    });
    if (!read_ok)
        throw BadRequestError("Cannot read the request body");
    return body;
}

json parse_annotation_payload(std::string_view body) {
    if (body.empty())
        return json::object();

    json payload;
    try {
        payload = json::parse(body);
    } catch (const json::parse_error &error) {
        throw BadRequestError(std::format("Invalid JSON body at byte {}", error.byte));
    }
    if (!payload.is_object()) {
        throw BadRequestError("Request body must be a JSON object");
    }
    return payload;
}

void handle_upload(AppState &state, const RequestTarget &target, const httplib::Request &request,
                   httplib::Response &response, const httplib::ContentReader &content_reader) {
    if (!request.is_multipart_form_data()) {
        throw BadRequestError("Uploads must use multipart/form-data");
    }

    const auto components = uri_path_components(target.path);
    const auto directory_path = components ? state.filesystem_path(*components) : std::nullopt;
    const auto &storage = state.storage();
    if (!directory_path || !fs::is_directory(storage.status(*directory_path))) {
        throw RequestNotFoundError("Upload directory not found: " + target.path);
    }

    UploadWriter writer(storage, *directory_path);
    const bool read_ok =
        content_reader([&writer](const httplib::FormData &part) { return writer.begin_part(part); },
                       [&writer](const char *data, std::size_t length) {
                           return writer.write_part(data, length);
                       });
    if (!read_ok)
        throw BadRequestError("Malformed or incomplete multipart upload");

    writer.finish_part();
    if (writer.uploaded_count() == 0)
        throw BadRequestError("No files were uploaded");

    // Redirect back to the directory, so a browser form submission ends on the
    // refreshed listing instead of a blank result page.
    response.status = http_see_other;
    response.set_header("Location", uri_path_from_components(*components, true));
}

void handle_post(AppState &state, const httplib::Request &request, httplib::Response &response,
                 const httplib::ContentReader &content_reader) {
    const auto target = split_request_target(request.target);
    respond(response, [&] {
        const bool is_text_content = target.path == text_route;
        const bool is_text = target.path == text_annotations_route;
        const bool is_image = target.path == image_annotations_route;
        const bool is_comments = target.path == comments_route;
        if (!is_text_content && !is_text && !is_image && !is_comments) {
            handle_upload(state, target, request, response, content_reader);
            return;
        }

        if (request.is_multipart_form_data()) {
            throw BadRequestError(
                "API requests must be JSON, not multipart/form-data");
        }

        const auto document_path = first_query_value(target.query, "path").value_or("/");
        const auto payload = parse_annotation_payload(read_annotation_body(content_reader));
        if (is_text_content) {
            send_json(response, state.replace_text(document_path, payload));
            return;
        }
        if (is_comments) {
            send_json(response, state.mutate_comments(document_path, payload));
            return;
        }
        send_json(response, is_text ? state.mutate_text(document_path, payload)
                                    : state.mutate_image(document_path, payload));
    });
}

void handle_mkcol(const AppState &state, const httplib::Request &request,
                  httplib::Response &response, const httplib::ContentReader &reader) {
    respond(response, [&] {
        auto has_body = request.get_header_value_u64("Content-Length") > 0;
        if (!has_body && request.has_header("Transfer-Encoding")) {
            const auto read_ok = reader([&has_body](const char *, std::size_t length) {
                has_body = length > 0;
                return !has_body;
            });
            if (!read_ok && !has_body)
                throw BadRequestError("Cannot read MKCOL request body");
        }
        if (has_body) {
            response.set_header("Connection", "close");
            throw HttpError(http_unsupported_media_type, "MKCOL requires an empty request body");
        }

        const auto target = split_request_target(request.target);
        auto components = uri_path_components(target.path);
        if (!components)
            throw BadRequestError("Invalid directory path: " + target.path);

        const auto uri = uri_path_from_components(*components);
        if (uri == "/" || uri == annotate_route || uri == text_route ||
            uri == text_annotations_route || uri == image_annotations_route ||
            uri == comments_route) {
            response.set_header("Allow", uri == annotate_route ? "GET, HEAD" : "GET, HEAD, POST");
            throw HttpError(http_method_not_allowed, "Path already exists: " + uri);
        }

        auto name = std::move(components->back());
        components->pop_back();
        const auto parent = state.filesystem_path(*components);
        const auto &storage = state.storage();
        if (!parent || !fs::is_directory(storage.status(*parent))) {
            throw HttpError(http_conflict, "Parent directory does not exist: " + uri);
        }
        const auto destination = *parent / name;
        if (!storage.create_directory(destination)) {
            const auto status = storage.status(destination, false);
            response.set_header("Allow",
                                fs::is_directory(status) ? "GET, HEAD, POST" : "GET, HEAD");
            throw HttpError(http_method_not_allowed, "Path already exists: " + uri);
        }

        response.status = http_created;
        response.set_header("Location", uri + '/');
    });
}

std::string log_timestamp() {
    const auto now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%d/%b/%Y %H:%M:%S", &local);
    return buffer;
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

template <class... Args>
void print_line(std::ostream &stream, std::format_string<Args...> format, Args &&...args) {
    stream << std::format(format, std::forward<Args>(args)...) << '\n';
}

int fail(std::string_view message) {
    print_line(std::cerr, "{}", message);
    return 1;
}

httplib::Server *active_server = nullptr;

extern "C" void handle_sigint(int) {
    if (active_server != nullptr)
        active_server->stop();
}

int serve(const Storage &storage, const fs::path &root, const std::string &initial_uri_path,
          const std::string &host, int port, bool sidecar_writable) {
    AppState state(storage, root, sidecar_writable);
    if (!sidecar_writable) {
        print_line(std::cout, "Sidecars read-only: existing .json files are loaded, new "
                              "annotations and comments are kept in memory for this run");
    }

    httplib::Server server;
    active_server = &server;
    server.set_tcp_nodelay(true);
    server.set_default_headers({{"Server", server_version}});
    server.set_logger([](const httplib::Request &request, const httplib::Response &response) {
        print_line(std::cout, "[{}] {} - \"{} {}\" {} -", log_timestamp(), request.remote_addr,
                   request.method, request.target, response.status);
    });

    // Uploads are streamed straight to disk, so the library's default 100 MiB
    // request-body ceiling would cap them. The annotation API enforces its own
    // much smaller JSON limit instead (see read_annotation_body).
    server.set_payload_max_length(0);

    // A 416 is generated by cpp-httplib while validating the Range header, so
    // send_file records the representation length for us to report here.
    server.set_post_routing_handler([](const httplib::Request &, httplib::Response &response) {
        if (response.status != http_range_not_satisfiable)
            return;
        const auto *download = response.user_data.get<DownloadSize>("download-size");
        if (download == nullptr)
            return;
        response.set_header("Content-Range", std::format("bytes */{}", download->bytes));
    });

    // HEAD is answered by the GET handler, with the body suppressed by the
    // library. POST and MKCOL inspect body framing through registered routes.
    server.set_pre_routing_handler(
        [&state](const httplib::Request &request, httplib::Response &response) {
            if (request.method == "GET" || request.method == "POST" || request.method == "MKCOL") {
                return httplib::Server::HandlerResponse::Unhandled;
            }
            if (request.method == "HEAD") {
                handle_get(state, request, response);
                return httplib::Server::HandlerResponse::Handled;
            }
            response.status = 501;
            response.set_content("Unsupported method: " + request.method, "text/plain");
            return httplib::Server::HandlerResponse::Handled;
        });
    server.Get(R"((.*))", [&state](const httplib::Request &request, httplib::Response &response) {
        handle_get(state, request, response);
    });
    server.Post(R"((.*))", [&state](const httplib::Request &request, httplib::Response &response,
                                    const httplib::ContentReader &content_reader) {
        handle_post(state, request, response, content_reader);
    });
    server.CustomRoute("MKCOL", R"((.*))",
                       [&state](const httplib::Request &request, httplib::Response &response,
                                const httplib::ContentReader &content_reader) {
                           handle_mkcol(state, request, response, content_reader);
                       });

    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);

    print_line(std::cout, "Root directory: {}", state.root_path().string());
    print_line(std::cout, "Directory view: http://{}:{}/", host, port);
    if (initial_uri_path != "/") {
        print_line(std::cout, "Annotation view: http://{}:{}/annotate?path={}", host, port,
                   percent_encode(initial_uri_path));
    }

    if (!server.listen(host, port)) {
        active_server = nullptr;
        return fail(std::format("Cannot listen on {}:{}", host, port));
    }

    active_server = nullptr;
    print_line(std::cout, "\nShutting down…");
    return 0;
}

} // namespace

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

int main(int argc, char **argv) {
    // Line-buffer stdout so a redirected log is written as lines are produced,
    // not in 4 KiB blocks when the process exits.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    CLI::App app{"Serve a UTF-8 text file or raster image, or a directory of them, for "
                 "annotating in the browser."};

    std::string path = ".";
    std::string host = "localhost";
    int port = 8000;
    bool no_sidecar = false;
    SshOptions ssh{
        .host = {}, .port = 22, .username = {}, .password = {}, .ed25519_key = {}, .rsa_key = {}};
    app.add_option("path", path,
                   "Relative or absolute file or directory path on the local or SSH host. "
                   "Relative to the current directory or SSH login directory (default: .)")
        ->capture_default_str();
    app.add_option("--host", host, "Host interface to bind to")->capture_default_str();
    app.add_option("--port", port, "Port to listen on")->capture_default_str();
    app.add_flag("--no-sidecar", no_sidecar,
                 "Read existing .json sidecar files but never write them; keep new "
                 "annotations and comments in memory for this run");
    const auto ssh_host = app.add_option("--ssh-host", ssh.host, "Serve files from this SSH host");
    app.add_option("--ssh-port", ssh.port, "SSH server port")
        ->check(CLI::Range(1U, 65535U))
        ->capture_default_str()
        ->needs(ssh_host);
    app.add_option("--ssh-username", ssh.username, "SSH login username (default: local username)")
        ->needs(ssh_host);
    const auto password =
        app.add_option("--ssh-password", ssh.password, "SSH login password")->needs(ssh_host);
    const auto ed25519 = app.add_option("--ssh-ed25519-key", ssh.ed25519_key,
                                        "Path to an unencrypted Ed25519 private key")
                             ->needs(ssh_host);
    const auto rsa =
        app.add_option("--ssh-rsa-key", ssh.rsa_key, "Path to an unencrypted RSA private key")
            ->needs(ssh_host);
    password->excludes(ed25519)->excludes(rsa);
    ed25519->excludes(rsa);
    const std::string ssh_auth_requirement =
        "--ssh-host requires exactly one of --ssh-password, --ssh-ed25519-key, or --ssh-rsa-key.";
    app.footer(ssh_auth_requirement);

    CLI11_PARSE(app, argc, argv);

    try {
        if (ssh_host->count() > 0) {
            if (ssh.host.empty())
                return fail("SSH host cannot be empty");
            if (!ssh.password && !ssh.ed25519_key && !ssh.rsa_key)
                return fail(ssh_auth_requirement);
        }
        const Storage storage(ssh);
        const fs::path requested_path(path);
        const auto target = storage.canonical(requested_path);
        if (!target)
            return fail("Path not found: " + path);
        const auto status = storage.status(*target);
        if (!fs::exists(status))
            return fail("Path not found: " + path);
        const auto is_directory = fs::is_directory(status);
        if (!is_directory && !fs::is_regular_file(status)) {
            return fail("Path must be a regular file or directory: " + path);
        }

        // Keep the name supplied on the command line, including a file symlink.
        const auto file_path = requested_path.has_filename() ? requested_path : *target;
        const auto parent = file_path.has_parent_path() ? file_path.parent_path() : fs::path(".");
        const auto root = is_directory ? target : storage.canonical(parent);
        if (!root)
            return fail("Directory not found: " + parent.string());
        const auto initial_uri_path =
            is_directory ? "/" : uri_path_from_components({file_path.filename().string()});

        if (!ssh.host.empty())
            print_line(std::cout, "SSH server: {}:{}", ssh.host, ssh.port);
        print_line(std::cout, "Serving {} {}", is_directory ? "directory" : "file",
                   target->string());
        return serve(storage, *root, initial_uri_path, host, port, !no_sidecar);
    } catch (const std::exception &error) {
        return fail(error.what());
    }
}
