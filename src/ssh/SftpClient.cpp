#include "ssh/SftpClient.h"

#include <libssh/libssh.h>
#include <libssh/sftp.h>

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace rdc {

namespace fs = std::filesystem;

static std::string failed(const std::string& what, const std::error_code& ec) { return ec ? what + ": " + ec.message() : ""; }

SftpClient::SftpClient(SessionListener& listener, SshConnection::Params params)
    : listener_(listener), params_(std::move(params))
{
}

void SftpClient::start(Done opened)
{
    if (worker_.joinable()) return;
    worker_ = std::jthread([this, opened = std::move(opened)](std::stop_token st) { run(st, opened); });
}

void SftpClient::stop()
{
    if (!worker_.joinable()) return;
    worker_.request_stop();
    {
        std::lock_guard lock(sshMutex_);
        if (ssh_) ssh_->abort();
        if (opening_) opening_->abort();
    }
    wake_.notify_all();
    worker_.join();
}

void SftpClient::post(std::function<void()> task)
{
    {
        std::lock_guard lock(mutex_);
        tasks_.push_back(std::move(task));
    }
    wake_.notify_all();
}

std::string SftpClient::error(const std::string& what) const
{
    if (!lost_.empty()) return what + ": " + lost_;
    const int code = sftp_ ? sftp_get_error(sftp_) : 0;
    switch (code) {
    case SSH_FX_NO_SUCH_FILE: return what + ": no such file";
    case SSH_FX_PERMISSION_DENIED: return what + ": permission denied";
    case SSH_FX_FILE_ALREADY_EXISTS: return what + ": it already exists";
    }
    return what + ": " + (sftp_ ? "SFTP error " + std::to_string(code) + ", " : "") + ssh_->lastError();
}

void SftpClient::run(std::stop_token stop, Done opened)
{
    if (local()) {
        const char* home = std::getenv("HOME");
#ifdef _WIN32
        if (!home) home = std::getenv("USERPROFILE");
#endif
        std::error_code ec;
        home_ = home ? home : fs::current_path(ec).string();
    } else {
        if (std::string failure = connect(); !failure.empty()) return opened(failure);
        if (char* path = sftp_canonicalize_path(sftp_, ".")) {
            home_ = path;
            ssh_string_free_char(path);
        }
    }
    opened("");

    std::stop_callback wakeOnStop(stop, [this] { wake_.notify_all(); });
    while (!stop.stop_requested()) {
        std::vector<std::function<void()>> tasks;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return !tasks_.empty() || stop.stop_requested(); });
            tasks.swap(tasks_);
        }
        for (auto& t : tasks) {
            if (!local() && !alive()) connect(); // dropped overnight or by the network: the terminal's own keeps alive, this one not
            t();
        }
    }
    if (sftp_) sftp_free(sftp_);
    sftp_ = nullptr;
}

std::string SftpClient::connect()
{
    const std::stop_token stop = worker_.get_stop_token();
    auto ssh = std::make_unique<SshConnection>(listener_, params_);
    {
        std::lock_guard lock(sshMutex_);
        opening_ = ssh.get();
    }
    std::string failure;
    sftp_session sftp = nullptr;
    if (!ssh->open([&] { return stop.stop_requested(); })) {
        failure = stop.stop_requested() || ssh->error().empty() ? "cancelled" : ssh->error();
    } else if (sftp = sftp_new(ssh->session()); !sftp || sftp_init(sftp) != SSH_OK) {
        failure = "Could not start SFTP: " + (sftp ? "SFTP error " + std::to_string(sftp_get_error(sftp)) + ", " : "") + ssh->lastError();
        if (sftp) sftp_free(sftp);
        sftp = nullptr;
    }
    std::lock_guard lock(sshMutex_);
    opening_ = nullptr;
    lost_ = failure;
    if (!sftp) return failure; // the old one stays, failing at once
    if (sftp_) sftp_free(sftp_);
    sftp_ = sftp;
    ssh_ = std::move(ssh);
    return "";
}

bool SftpClient::alive() const { return sftp_ && ssh_is_connected(ssh_->session()); }

// a name a server could send to write elsewhere
static bool unsafeName(const std::string& name)
{
#ifdef _WIN32
    if (name.find('\\') != std::string::npos) return true;
#endif
    return name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos;
}

void SftpClient::list(std::string path, std::function<void(std::vector<Entry>, std::string)> done)
{
    post([this, path = std::move(path), done = std::move(done)] {
        if (local()) {
            std::string failure;
            std::vector<Entry> entries = localList(path, failure);
            return done(std::move(entries), failure);
        }
        sftp_dir dir = sftp_opendir(sftp_, path.c_str());
        if (!dir && !alive() && connect().empty()) dir = sftp_opendir(sftp_, path.c_str()); // found dropped just now: listing again is harmless
        if (!dir) return done({}, error("Cannot open " + path));
        std::vector<Entry> entries;
        while (sftp_attributes a = sftp_readdir(sftp_, dir)) {
            if (!unsafeName(a->name)) {
                bool directory = a->type == SSH_FILEXFER_TYPE_DIRECTORY;
                if (a->type == SSH_FILEXFER_TYPE_SYMLINK) // a linked folder opens as one
                    if (sftp_attributes target = sftp_stat(sftp_, (path + "/" + a->name).c_str())) {
                        directory = target->type == SSH_FILEXFER_TYPE_DIRECTORY;
                        sftp_attributes_free(target);
                    }
                entries.push_back({a->name, a->size, int64_t(a->mtime), directory, a->permissions & 07777});
            }
            sftp_attributes_free(a);
        }
        const bool whole = sftp_dir_eof(dir);
        sftp_closedir(dir);
        if (!whole) return done({}, error("Cannot read " + path));
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
            return a.directory != b.directory ? a.directory : a.name < b.name;
        });
        done(std::move(entries), "");
    });
}

std::vector<SftpClient::Entry> SftpClient::localList(const std::string& path, std::string& failure)
{
    std::vector<Entry> entries;
    std::error_code ec;
    for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code ignored;
        Entry e;
        e.name = it->path().filename().string();
        e.directory = it->is_directory(ignored); // a linked folder opens as one
        if (!e.directory) e.size = it->is_regular_file(ignored) ? it->file_size(ignored) : 0;
        const fs::file_time_type changed = it->last_write_time(ignored);
        if (!ignored) // shortcut: file_clock to system_clock by the offset now; clock_cast is missing on some platforms
            e.mtime = std::chrono::duration_cast<std::chrono::seconds>(
                          (changed - fs::file_time_type::clock::now() + std::chrono::system_clock::now()).time_since_epoch())
                          .count();
        e.permissions = unsigned(it->symlink_status(ignored).permissions()) & 07777u;
        entries.push_back(std::move(e));
    }
    failure = failed("Cannot open " + path, ec);
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        return a.directory != b.directory ? a.directory : a.name < b.name;
    });
    return failure.empty() ? entries : std::vector<Entry>{};
}

std::string SftpClient::copyLocal(const std::string& from, const std::string& to)
{
    std::error_code ec;
    fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing | fs::copy_options::copy_symlinks, ec);
    return failed("Cannot copy " + from, ec);
}

void SftpClient::download(std::string remote, std::string local, Done done)
{
    post([this, remote = std::move(remote), local = std::move(local), done = std::move(done)] { done(fetch(remote, local)); });
}

void SftpClient::upload(std::string local, std::string remote, Done done)
{
    post([this, local = std::move(local), remote = std::move(remote), done = std::move(done)] { done(send(local, remote)); });
}

std::string SftpClient::fetch(const std::string& remote, const std::string& local)
{
    if (this->local()) return copyLocal(remote, local);
    sftp_attributes a = sftp_stat(sftp_, remote.c_str());
    if (!a) return error("Cannot open " + remote);
    const bool directory = a->type == SSH_FILEXFER_TYPE_DIRECTORY;
    sftp_attributes_free(a);
    if (!directory) return fetchFile(remote, local);
    std::error_code ec;
    if (!std::filesystem::create_directory(local, ec) && !std::filesystem::is_directory(local, ec)) return "Cannot create " + local;
    sftp_dir dir = sftp_opendir(sftp_, remote.c_str());
    if (!dir) return error("Cannot open " + remote);
    std::string failure;
    while (sftp_attributes e = sftp_readdir(sftp_, dir)) {
        const std::string name = e->name;
        const bool link = e->type == SSH_FILEXFER_TYPE_SYMLINK;
        sftp_attributes_free(e);
        if (!failure.empty() || unsafeName(name)) continue;
        const std::string path = remote + "/" + name;
        if (link) { // a linked file comes along, a linked folder not: it could lead back up
            sftp_attributes target = sftp_stat(sftp_, path.c_str());
            const bool file = target && target->type == SSH_FILEXFER_TYPE_REGULAR;
            if (target) sftp_attributes_free(target);
            if (!file) continue;
        }
        failure = fetch(path, local + "/" + name);
    }
    if (failure.empty() && !sftp_dir_eof(dir)) failure = error("Cannot read " + remote); // not its end: an error
    sftp_closedir(dir);
    return failure;
}

std::string SftpClient::fetchFile(const std::string& remote, const std::string& local)
{
    sftp_file in = sftp_open(sftp_, remote.c_str(), O_RDONLY, 0);
    if (!in) return error("Cannot open " + remote);
    // temp name + rename: a failed transfer never replaces an existing file
    const std::string partial = local + ".part";
    FILE* out = fopen(partial.c_str(), "wb");
    std::string failure = out ? "" : "Cannot write " + partial;
    char buffer[65536];
    while (failure.empty()) {
        const ssize_t n = sftp_read(in, buffer, sizeof buffer);
        if (n == 0) break;
        if (n < 0) failure = error("Read failed on " + remote);
        else if (fwrite(buffer, 1, size_t(n), out) != size_t(n)) failure = "Write failed on " + partial;
    }
    sftp_close(in);
    if (out && fclose(out) != 0 && failure.empty()) failure = "Write failed on " + partial;
    std::error_code ec;
    if (failure.empty()) std::filesystem::rename(partial, local, ec); // replaces, on Windows too
    if (ec) failure = "Cannot rename to " + local;
    if (!failure.empty()) std::remove(partial.c_str());
    return failure;
}

std::string SftpClient::send(const std::string& local, const std::string& remote)
{
    if (this->local()) return copyLocal(local, remote);
    std::error_code ec;
    if (!fs::is_directory(local, ec)) return sendFile(local, remote);
    if (sftp_mkdir(sftp_, remote.c_str(), 0755) != 0) {
        sftp_attributes a = sftp_stat(sftp_, remote.c_str()); // there already: filled
        const bool directory = a && a->type == SSH_FILEXFER_TYPE_DIRECTORY;
        if (a) sftp_attributes_free(a);
        if (!directory) return error("Cannot create " + remote);
    }
    for (fs::directory_iterator it(local, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_symlink(ec) && it->is_directory(ec)) continue; // could lead back up
        if (std::string failure = send(it->path().string(), remote + "/" + it->path().filename().string()); !failure.empty()) return failure;
    }
    return ec ? "Cannot read " + local : "";
}

std::string SftpClient::sendFile(const std::string& local, const std::string& remote)
{
    FILE* in = fopen(local.c_str(), "rb");
    if (!in) return "Cannot read " + local;
    sftp_file out = sftp_open(sftp_, remote.c_str(), O_WRONLY | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
    std::string failure = out ? "" : error("Cannot create " + remote);
    char buffer[65536];
    while (failure.empty()) {
        const size_t n = fread(buffer, 1, sizeof buffer, in);
        if (n == 0) {
            if (ferror(in)) failure = "Read failed on " + local;
            break;
        }
        for (size_t at = 0; failure.empty() && at < n;) { // libssh writes at most the server's limit at a time, 32 KB on older OpenSSH
            const ssize_t written = sftp_write(out, buffer + at, n - at);
            if (written <= 0) failure = error("Write failed on " + remote);
            else at += size_t(written);
        }
    }
    fclose(in);
    if (out) sftp_close(out);
    return failure;
}

void SftpClient::call(std::function<int()> op, std::string failure, Done done)
{
    post([this, op = std::move(op), failure = std::move(failure), done = std::move(done)] { done(op() == 0 ? "" : error(failure)); });
}

void SftpClient::rename(std::string from, std::string to, Done done)
{
    post([this, from = std::move(from), to = std::move(to), done = std::move(done)] {
        if (local()) {
            std::error_code ec;
            if (fs::exists(fs::symlink_status(to, ec))) return done(fs::path(to).filename().string() + " already exists");
            fs::rename(from, to, ec);
            return done(failed("Cannot rename " + from, ec));
        }
        if (sftp_attributes a = sftp_lstat(sftp_, to.c_str())) { // libssh's posix-rename would replace it
            sftp_attributes_free(a);
            return done(to.substr(to.find_last_of('/') + 1) + " already exists");
        }
        done(sftp_rename(sftp_, from.c_str(), to.c_str()) == 0 ? "" : error("Cannot rename " + from));
    });
}

int SftpClient::removeTree(const std::string& path)
{
    sftp_attributes a = sftp_lstat(sftp_, path.c_str()); // a link is removed, not followed
    if (!a) return -1;
    const bool directory = a->type == SSH_FILEXFER_TYPE_DIRECTORY;
    sftp_attributes_free(a);
    if (!directory) return sftp_unlink(sftp_, path.c_str());
    if (sftp_dir dir = sftp_opendir(sftp_, path.c_str())) {
        int rc = 0;
        while (sftp_attributes e = sftp_readdir(sftp_, dir)) {
            if (rc == 0 && strcmp(e->name, ".") != 0 && strcmp(e->name, "..") != 0) rc = removeTree(path + "/" + e->name);
            sftp_attributes_free(e);
        }
        sftp_closedir(dir);
        if (rc != 0) return rc;
    }
    return sftp_rmdir(sftp_, path.c_str());
}

void SftpClient::remove(std::string path, Done done)
{
    if (local()) return post([path, done = std::move(done)] {
        std::error_code ec;
        fs::remove_all(path, ec); // a link is removed, not followed
        done(failed("Cannot delete " + path, ec));
    });
    call([this, path] { return removeTree(path); }, "Cannot delete " + path, std::move(done));
}

void SftpClient::makeFolder(std::string path, Done done)
{
    if (local()) return post([path, done = std::move(done)] {
        std::error_code ec;
        if (!fs::create_directory(path, ec) && !ec) return done(fs::path(path).filename().string() + " already exists");
        done(failed("Cannot create " + path, ec));
    });
    call([this, path] { return sftp_mkdir(sftp_, path.c_str(), 0755); }, "Cannot create " + path, std::move(done));
}

void SftpClient::makeFile(std::string path, Done done)
{
    if (local()) return post([path, done = std::move(done)] {
        FILE* f = std::fopen(path.c_str(), "wx"); // not over an existing one
        if (f) std::fclose(f);
        done(f ? "" : "Cannot create " + path + ": " + std::strerror(errno));
    });
    call([this, path] {
        sftp_file f = sftp_open(sftp_, path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        return f ? sftp_close(f) : -1;
    }, "Cannot create " + path, std::move(done));
}

void SftpClient::setPermissions(std::string path, unsigned mode, Done done)
{
    if (local()) return post([path, mode, done = std::move(done)] {
        std::error_code ec;
        fs::permissions(path, fs::perms(mode & 07777u), ec);
        done(failed("Cannot change " + path, ec));
    });
    call([this, path, mode] { return sftp_chmod(sftp_, path.c_str(), mode); }, "Cannot change " + path, std::move(done));
}

} // namespace rdc
