#include "common.h"
#include <iostream>
#include <fstream>
#include <thread>
#include <mutex>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

namespace fs = std::filesystem;

static std::mutex log_mu;

static void log(const std::string& addr, const std::string& msg) {
    auto t = std::time(nullptr);
    char buf[32];
    std::tm time{};
    localtime_r(&t, &time);
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &time);
    std::lock_guard<std::mutex> lk(log_mu);
    std::cout << "[" << buf << "] [" << addr << "] " << msg << "\n" << std::flush;
}

static bool send_status(int fd, bool ok, const std::string& msg) {
    std::string s = (ok ? "OK " : "ERR ") + msg + "\n";
    return send_all(fd, s.c_str(), s.size());
}

// Stage each upload in the destination directory so rename publishes it atomically.
class PendingUpload {
public:
    PendingUpload() {
        const int fd = mkstemp(path_);
        if (fd < 0) return;
        created_ = true;
        file_ = fdopen(fd, "wb");
        if (!file_) close(fd);
    }

    PendingUpload(const PendingUpload&) = delete;
    PendingUpload& operator=(const PendingUpload&) = delete;

    ~PendingUpload() {
        if (file_) std::fclose(file_);
        if (created_) unlink(path_);
    }

    bool ready() const { return file_ != nullptr; }

    bool write(const char* data, size_t bytes) {
        return std::fwrite(data, 1, bytes, file_) == bytes;
    }

    bool publish(const fs::path& destination) {
        const int result = std::fclose(file_);
        file_ = nullptr;
        if (result != 0 || std::rename(path_, destination.c_str()) != 0) return false;
        created_ = false;
        return true;
    }

private:
    char path_[sizeof("uploads/.incoming-XXXXXX")] = "uploads/.incoming-XXXXXX";
    std::FILE* file_ = nullptr;
    bool created_ = false;
};

static void handle_upload(int fd, const FileHeader& hdr, const std::string& addr) {
    const auto fname = fs::path(hdr.name).filename().string();
    if (fname.empty() || fname[0] == '.') { send_status(fd, false, "invalid filename"); return; }
    const uint64_t total = hdr.size;
    log(addr, "UPLOAD " + fname + " (" + std::to_string(total) + " bytes)");

    PendingUpload upload;
    if (!upload.ready()) { send_status(fd, false, "server could not open file"); return; }
    if (!send_status(fd, true, "ready")) return;

    char buf[BUF_SIZE];
    uint64_t received = 0;
    while (received < total) {
        const size_t chunk = std::min<uint64_t>(BUF_SIZE, total - received);
        if (!recv_all(fd, buf, chunk)) {
            log(addr, "upload interrupted");
            return;
        }
        if (!upload.write(buf, chunk)) { send_status(fd, false, "server write failed"); return; }
        received += chunk;
    }
    const fs::path destination = fs::path("uploads") / fname;
    if (!upload.publish(destination)) { send_status(fd, false, "server publish failed"); return; }
    log(addr, "upload complete: " + destination.string());
    send_status(fd, true, "upload complete (" + std::to_string(received) + " bytes)");
}

static void handle_download(int fd, const FileHeader& hdr, const std::string& addr) {
    std::string fname = fs::path(std::string(hdr.name)).filename().string();
    if (fname.empty() || fname[0] == '.') { send_status(fd, false, "invalid filename"); return; }
    log(addr, "DOWNLOAD " + fname);

    std::string path = "uploads/" + fname;
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto end = in.tellg();
    if (end < 0 || !in.seekg(0)) { send_status(fd, false, "server could not read file"); return; }
    const auto size = static_cast<uint64_t>(end);

    // Send size first, then data
    std::string header = "OK " + std::to_string(size) + "\n";
    if (!send_all(fd, header.c_str(), header.size())) return;

    char buf[BUF_SIZE];
    uint64_t sent = 0;
    while (sent < size) {
        const size_t chunk = std::min<uint64_t>(BUF_SIZE, size - sent);
        if (!in.read(buf, chunk) || !send_all(fd, buf, chunk)) {
            log(addr, "download interrupted");
            return;
        }
        sent += chunk;
    }
    log(addr, "download complete: " + fname + " (" + std::to_string(sent) + " bytes)");
}

static void client_session(int fd, const std::string& addr) {
    log(addr, "connected");
    FileHeader hdr{};
    if (!recv_all(fd, &hdr, sizeof(hdr))) {
        log(addr, "failed to read header");
        close(fd);
        return;
    }

    if (!std::memchr(hdr.name, '\0', sizeof(hdr.name))) {
        send_status(fd, false, "invalid filename");
    } else if (std::memcmp(hdr.cmd, "UPLOAD\0", 8) == 0) handle_upload(fd, hdr, addr);
    else if (std::strncmp(hdr.cmd, "DOWNLOAD", 8) == 0) handle_download(fd, hdr, addr);
    else send_status(fd, false, "unknown command");

    close(fd);
    log(addr, "disconnected");
}

int main() {
    std::error_code ec;
    fs::create_directories("uploads", ec);
    if (ec) { std::cerr << "cannot create uploads directory: " << ec.message() << "\n"; return 1; }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }

    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(PORT);

    if (bind(srv, (sockaddr*)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }
    if (listen(srv, 32) < 0) { perror("listen"); return 1; }

    std::cout << "File Transfer Server listening on port " << PORT << "\n"
              << "Uploads saved to ./uploads/\n";

    while (true) {
        sockaddr_in cli{};
        socklen_t len = sizeof(cli);
        int fd = accept(srv, (sockaddr*)&cli, &len);
        if (fd < 0) { perror("accept"); continue; }
        std::string cli_addr = std::string(inet_ntoa(cli.sin_addr))
                             + ":" + std::to_string(ntohs(cli.sin_port));
        std::thread(client_session, fd, cli_addr).detach();
    }
}
