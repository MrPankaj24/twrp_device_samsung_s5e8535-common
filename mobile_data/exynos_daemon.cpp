/* SPDX-License-Identifier: Apache-2.0 */
#include "aera_mobile/client.hpp"
#include <cutils/properties.h>
#include <fcntl.h>
#include <json/json.h>
#include <net/if.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace aera::mobile {
namespace {

constexpr const char* kDirectory = "/tmp/aera-cellular";
constexpr const char* kInterface = "rmnet0";
constexpr const char* kCpifBoot = "/dev/umts_boot0";
constexpr const char* kCpifIpc = "/dev/umts_ipc0";
constexpr const char* kCbdPath = "/vendor/bin/cbd";
constexpr const char* kRildPath = "/vendor/bin/hw/rild";

std::atomic<bool> cancel{false}, exiting{false}, working{false};
std::mutex state_mutex, completion_mutex;
std::condition_variable completion;
Json::Value status(Json::objectValue);

std::string Read(const std::string& path, size_t maximum = 16384) {
    Fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (fd.get() < 0) return {};
    std::string result;
    char buffer[1024];
    while (result.size() < maximum) {
        ssize_t n = read(fd.get(), buffer, std::min(sizeof(buffer), maximum - result.size()));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        result.append(buffer, n);
    }
    while (!result.empty() && (result.back() == '\n' || result.back() == '\r')) {
        result.pop_back();
    }
    return result;
}

bool Write(const std::string& path, const std::string& value, int flags = O_WRONLY, mode_t mode = 0600) {
    Fd fd(open(path.c_str(), flags | O_CLOEXEC | O_NOFOLLOW, mode));
    if (fd.get() < 0) return false;
    if ((flags & O_CREAT) && fchmod(fd.get(), mode)) return false;
    size_t off = 0;
    while (off < value.size()) {
        ssize_t n = write(fd.get(), value.data() + off, value.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        off += n;
    }
    return true;
}

void SaveLocked() {
    status["boot_id"] = Read("/proc/sys/kernel/random/boot_id");
    status["pid"] = getpid();
    status["version"] = 1;
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    if (Write(std::string(kStatus) + ".new", Json::writeString(builder, status),
              O_WRONLY | O_CREAT | O_TRUNC)) {
        rename((std::string(kStatus) + ".new").c_str(), kStatus);
    }
}

void Phase(const std::string& state, const std::string& message) {
    std::lock_guard<std::mutex> lock(state_mutex);
    status["state"] = state;
    status["message"] = message;
    SaveLocked();
    fprintf(stderr, "mobile(exynos): %s: %s\n", state.c_str(), message.c_str());
}

void ClearConnectionLocked() {
    status["active_subscription"] = 0;
    status["connected"] = false;
    status["registered"] = false;
    status["signal_valid"] = false;
    status["bars"] = -1;
    status["signal_dbm"] = 0;
    for (const char* key :
         {"address", "gateway", "interface", "operator", "technology", "dns1", "dns2",
          "effective_apn"}) {
        status[key] = "";
    }
    status.removeMember("mtu");
}

void CheckCancelled() {
    if (cancel.load()) throw std::runtime_error("Connection cancelled");
}

void Delay(unsigned milliseconds) {
    for (unsigned elapsed = 0; elapsed < milliseconds; elapsed += 50) {
        CheckCancelled();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

int Run(const std::vector<std::string>& args) {
    if (args.empty()) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        std::vector<char*> argv;
        for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        execv(argv[0], argv.data());
        _exit(127);
    }
    int code = 0;
    while (waitpid(pid, &code, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(code) ? WEXITSTATUS(code) : -1;
}

pid_t Spawn(const std::string& path, const std::vector<std::string>& args) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(path.c_str()));
        for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        execv(path.c_str(), argv.data());
        _exit(127);
    }
    return pid;
}

void StopChild(pid_t& pid) {
    if (pid <= 0) return;
    kill(pid, SIGTERM);
    for (int i = 0; i < 40; ++i) {
        int result = 0;
        if (waitpid(pid, &result, WNOHANG) != 0) {
            pid = -1;
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    pid = -1;
}

std::string Capability() {
    if (access(kCpifBoot, F_OK) != 0 || access(kCpifIpc, F_OK) != 0) {
        return "Exynos CPIF modem nodes (/dev/umts_boot0, /dev/umts_ipc0) are unavailable";
    }
    if (access("/sys/class/net/rmnet0", F_OK) != 0) {
        return "Exynos rmnet0 network interface is unavailable";
    }
    if (access(kCbdPath, X_OK) != 0 || access(kRildPath, X_OK) != 0) {
        return "Mount /vendor first for Exynos modem daemon (cbd/rild)";
    }
    return {};
}

struct ExynosSession {
    Fd lease;
    pid_t cbd_pid = -1;
    pid_t rild_pid = -1;
    bool link_up = false;
    bool established = false;

    void Connect(const std::string& apn, int subscription) {
        lease.reset(open(kLease, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (lease.get() < 0 || flock(lease.get(), LOCK_SH | LOCK_NB)) {
            throw std::runtime_error("Finish the current storage operation first");
        }
        const auto reason = Capability();
        if (!reason.empty()) throw std::runtime_error(reason);

        Phase("starting", "Starting Exynos Shannon modem (cbd/rild)");
        cbd_pid = Spawn(kCbdPath, {"-d"});
        Delay(1500);
        if (cbd_pid > 0 && waitpid(cbd_pid, nullptr, WNOHANG) > 0) {
            cbd_pid = -1;
        }
        rild_pid = Spawn(kRildPath, {});
        Delay(1500);

        Phase("registering", "Waiting for Exynos CPIF network interface");
        Run({"/system/bin/ip", "link", "set", kInterface, "up"});
        link_up = true;

        {
            std::lock_guard<std::mutex> lock(state_mutex);
            status["active_subscription"] = subscription > 0 ? subscription : 1;
            status["effective_apn"] = apn;
            status["interface"] = kInterface;
            SaveLocked();
        }

        // Wait for carrier or external RIL bring-up while honoring cancellation.
        for (int attempt = 0; attempt < 30; ++attempt) {
            CheckCancelled();
            if (Read(std::string("/sys/class/net/") + kInterface + "/operstate") == "up") {
                break;
            }
            Delay(500);
        }

        throw std::runtime_error(
            "Exynos CPIF/RILD started; stock vendor RIL IPC/PDP provisioning is required for data");
    }

    void Stop() {
        if (link_up) {
            Run({"/system/bin/ip", "link", "set", kInterface, "down"});
            link_up = false;
        }
        StopChild(rild_pid);
        StopChild(cbd_pid);
        lease.reset();
    }
};

void Worker(std::string apn, int subscription) {
    std::string failure;
    while (!cancel.load()) {
        ExynosSession session;
        try {
            session.Connect(apn, subscription);
        } catch (const std::exception& e) {
            if (!cancel.load()) failure = e.what();
        }
        Phase("stopping", "Disconnecting mobile data");
        session.Stop();
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            ClearConnectionLocked();
        }
        break;
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        status["enabled"] = false;
        status["connected"] = false;
        status["registered"] = false;
        status["signal_valid"] = false;
        status["bars"] = -1;
        status["technology"] = "";
        status["address"] = "";
    }
    if (cancel.load()) failure.clear();
    Phase(failure.empty() ? "off" : "error",
          failure.empty() ? "Mobile data is off" : failure);
    {
        std::lock_guard<std::mutex> lock(completion_mutex);
        working.store(false);
    }
    completion.notify_all();
}

bool Disconnect() {
    cancel.store(true);
    std::unique_lock<std::mutex> lock(completion_mutex);
    return completion.wait_for(lock, std::chrono::seconds(60), [] { return !working.load(); });
}

void OnSignal(int) {
    cancel.store(true);
    exiting.store(true);
}

int Main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "connect") {
        Json::Value config;
        config["apn"] = argv[2];
        if (strlen(argv[3]) != 1 || argv[3][0] < '0' || argv[3][0] > '2') return 2;
        config["subscription"] = argv[3][0] - '0';
        Json::StreamWriterBuilder builder;
        builder["indentation"] = "";
        std::string reply;
        bool ok = Request("connect " + Json::writeString(builder, config), &reply) && reply == "OK";
        fprintf(stdout, "%s\n", reply.c_str());
        return ok ? 0 : 1;
    }
    if (argc > 1 && std::string(argv[1]) == "disconnect") {
        std::string reply;
        return Request("disconnect", &reply, 65000) && reply == "OK" ? 0 : 1;
    }
    if (argc != 1) return 2;

    char mode[PROPERTY_VALUE_MAX]{};
    property_get("ro.bootmode", mode, "");
    if (strcmp(mode, "recovery")) return 1;

    umask(0077);
    if (mkdir(kDirectory, 0700) && errno != EEXIST) return 1;
    struct statfs fs {};
    if (statfs(kDirectory, &fs) ||
        (static_cast<unsigned long>(fs.f_type) != 0x01021994UL &&
         static_cast<unsigned long>(fs.f_type) != 0x858458f6UL)) {
        return 1;
    }
    Fd instance(open("/tmp/aera-cellular-daemon.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (instance.get() < 0 || flock(instance.get(), LOCK_EX | LOCK_NB)) return 1;

    Fd server(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, kSocket);
    unlink(kSocket);
    if (server.get() < 0 ||
        bind(server.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) ||
        listen(server.get(), 4)) {
        return 1;
    }
    chmod(kSocket, 0600);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, OnSignal);
    signal(SIGINT, OnSignal);

    const auto cap = Capability();
    status["available"] = cap.empty();
    status["enabled"] = false;
    status["connected"] = false;
    status["bars"] = -1;
    Phase("off", cap.empty() ? "Mobile data is off" : cap);

    std::thread worker;
    while (!exiting.load()) {
        pollfd p{server.get(), POLLIN, 0};
        if (poll(&p, 1, 250) <= 0) continue;
        Fd client(accept4(server.get(), nullptr, nullptr, SOCK_CLOEXEC));
        if (client.get() < 0) continue;
        ucred credentials{};
        socklen_t length = sizeof(credentials);
        if (getsockopt(client.get(), SOL_SOCKET, SO_PEERCRED, &credentials, &length) ||
            credentials.uid != 0) {
            continue;
        }
        pollfd request_poll{client.get(), POLLIN, 0};
        if (poll(&request_poll, 1, 250) <= 0) continue;
        char buffer[1024];
        ssize_t count = recv(client.get(), buffer, sizeof(buffer), MSG_TRUNC);
        if (count <= 0 || count >= static_cast<ssize_t>(sizeof(buffer))) continue;
        std::string command(buffer, count), reply = "ERROR";
        if (command == "disconnect") {
            reply = Disconnect() ? "OK" : "Modem is still stopping. Reboot before flashing";
        } else if (command == "disconnect-async") {
            cancel.store(true);
            reply = "OK";
        } else if (command.rfind("connect ", 0) == 0 && !working.load()) {
            Json::CharReaderBuilder reader;
            Json::Value config;
            std::string error;
            std::istringstream input(command.substr(8));
            if (Json::parseFromStream(reader, input, &config, &error) && config.isObject() &&
                config["apn"].isString() && config["subscription"].isInt()) {
                std::string apn = config["apn"].asString();
                int subscription = config["subscription"].asInt();
                bool valid = apn.size() <= 100 && subscription >= 0 && subscription <= 2;
                for (unsigned char c : apn) {
                    valid &= (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                             (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
                }
                if (valid) {
                    if (worker.joinable()) worker.join();
                    cancel.store(false);
                    working.store(true);
                    {
                        std::lock_guard<std::mutex> lock(state_mutex);
                        ClearConnectionLocked();
                        status["enabled"] = true;
                        status["subscription"] = subscription;
                        status["apn"] = apn;
                        SaveLocked();
                    }
                    worker = std::thread(Worker, apn, subscription);
                    reply = "OK";
                } else {
                    reply = "Invalid APN or SIM selection";
                }
            }
        }
        send(client.get(), reply.data(), reply.size(), MSG_NOSIGNAL);
    }
    Disconnect();
    if (worker.joinable()) worker.join();
    unlink(kSocket);
    return 0;
}

}  // namespace
}  // namespace aera::mobile

int main(int argc, char** argv) { return aera::mobile::Main(argc, argv); }
