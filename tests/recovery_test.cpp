#include "lsm/kvstore.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "lsm/utilities.h"
#include "test_framework.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace lsm;

namespace {

#ifdef _WIN32
std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) {
        return L"";
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), len);
    return w;
}
#endif

int runWorkerAndKillWhenReady(const std::string& worker_path,
                              const std::filesystem::path& db_dir,
                              const std::filesystem::path& signal_file) {
#ifdef _WIN32
    std::wstring cmd = L"\"" + utf8ToWide(worker_path) + L"\" \"" + db_dir.wstring() +
                       L"\" wal_wait_kill \"" + signal_file.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');

    if (!CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                        &si, &pi)) {
        return -1;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!std::filesystem::exists(signal_file)) {
        if (std::chrono::steady_clock::now() > deadline) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return -2;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // Hard-kill the child process immediately (simulating sudden crash).
    TerminateProcess(pi.hProcess, 137);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
#else
    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        execl(worker_path.c_str(), worker_path.c_str(), db_dir.c_str(),
              "wal_wait_kill", signal_file.c_str(), nullptr);
        _exit(127);
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!std::filesystem::exists(signal_file)) {
        if (std::chrono::steady_clock::now() > deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
            return -2;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    kill(pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, 0);
    return 0;
#endif
}

int runWorkerExit(const std::string& worker_path,
                  const std::filesystem::path& db_dir,
                  const std::string& mode) {
#ifdef _WIN32
    std::wstring cmd = L"\"" + utf8ToWide(worker_path) + L"\" \"" + db_dir.wstring() +
                       L"\" " + utf8ToWide(mode);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');
    if (!CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                        &si, &pi)) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD exit_code = 0;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exit_code);
#else
    pid_t pid = fork();
    if (pid == 0) {
        execl(worker_path.c_str(), worker_path.c_str(), db_dir.c_str(), mode.c_str(), nullptr);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
#endif
}

}  // namespace

TEST_CASE(subprocess_hard_kill_recovers_wal_writes) {
    test::TempDir tmp("crash_kill");
    const std::filesystem::path db_dir = tmp.path / "db";
    const std::filesystem::path signal_file = tmp.path / "ready.sig";

    const int rc = runWorkerAndKillWhenReady(LSM_CRASH_WORKER_PATH, db_dir, signal_file);
    ASSERT_EQ(rc, 0);

    Config cfg;
    cfg.wal_sync_mode = SyncMode::kSync;
    KVStore recovered(db_dir, cfg);
    ASSERT_EQ(*recovered.get("A"), "100");
    ASSERT_EQ(*recovered.get("B"), "200");
    ASSERT_EQ(*recovered.get("C"), "300");
}

TEST_CASE(subprocess_abort_after_flush_recovers_sstable_and_wal) {
    test::TempDir tmp("crash_flush");
    const std::filesystem::path db_dir = tmp.path / "db";

    const int exit_code = runWorkerExit(LSM_CRASH_WORKER_PATH, db_dir, "flush_and_abort");
    ASSERT_EQ(exit_code, 137);

    Config cfg;
    cfg.wal_sync_mode = SyncMode::kSync;
    KVStore recovered(db_dir, cfg);
    ASSERT_TRUE(recovered.sstableCount() >= 1);
    ASSERT_EQ(*recovered.get("k_0"), "overwritten_in_wal");
    ASSERT_FALSE(recovered.get("k_1").has_value());
    ASSERT_EQ(*recovered.get("k_2"), std::string(40, 'x') + "2");
    ASSERT_EQ(*recovered.get("extra"), "999");
}

TEST_CASE(interrupted_manifest_and_temp_files_cleaned_safely) {
    test::TempDir tmp("crash_manifest");
    Config cfg;
    cfg.wal_sync_mode = SyncMode::kFlush;

    {
        KVStore db(tmp.path, cfg);
        db.put("k1", "v1");
        db.flush();
        db.close();
    }

    // Simulate interrupted manifest and interrupted SSTable temp files.
    {
        std::ofstream mtmp(tmp.path / "MANIFEST.tmp", std::ios::binary);
        mtmp << "LSM-MANIFEST-V1\ncorrupted_partial";
    }
    {
        std::ofstream stmp(tmp.path / "sst_000099.sst.tmp", std::ios::binary);
        stmp << "partial_sst";
    }
    {
        std::ofstream orphan(tmp.path / "sst_000099.sst", std::ios::binary);
        orphan << "unregistered_sst";
    }

    KVStore recovered(tmp.path, cfg);
    ASSERT_EQ(*recovered.get("k1"), "v1");
    ASSERT_FALSE(std::filesystem::exists(tmp.path / "MANIFEST.tmp"));
    ASSERT_FALSE(std::filesystem::exists(tmp.path / "sst_000099.sst.tmp"));
    ASSERT_FALSE(std::filesystem::exists(tmp.path / "sst_000099.sst"));
}

TEST_CASE(corrupted_manifest_or_wal_raises_error_instead_of_silent_data_loss) {
    test::TempDir tmp("crash_corrupt");
    Config cfg;
    cfg.wal_sync_mode = SyncMode::kFlush;

    {
        KVStore db(tmp.path, cfg);
        db.put("safe", "value");
        db.flush();
        db.close();
    }

    // Corrupt MANIFEST.
    {
        std::fstream fs(tmp.path / "MANIFEST", std::ios::binary | std::ios::in | std::ios::out);
        fs.seekp(20);
        char bad = '!';
        fs.write(&bad, 1);
    }

    ASSERT_THROWS(KVStore(tmp.path, cfg));
}

int main() {
    return test::runAllTests("recovery_test");
}
