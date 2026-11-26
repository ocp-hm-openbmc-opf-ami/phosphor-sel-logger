// Tests for the static helpers in src/sel_logger.cpp (SEL file handling,
// record ID bookkeeping, OEM records and policy lookup). The production file
// is compiled into this test with main() renamed so its static functions can
// be called directly. The code under test uses fixed paths under /var/log, so
// every test is skipped unless that directory is writable and holds no
// pre-existing SEL files.
#define main sel_logger_main
#include "../src/sel_logger.cpp"
#undef main

#ifdef FAIL
#undef FAIL
#endif
#ifdef ERROR
#undef ERROR
#endif

#include <sched.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>

#include <gtest/gtest.h>

namespace
{

namespace fs = std::filesystem;

#define REQUIRE_WRITABLE()                                                     \
    do                                                                         \
    {                                                                          \
        if (!writable)                                                         \
        {                                                                      \
            GTEST_SKIP() << "/var/log is not writable";                        \
        }                                                                      \
    } while (0)

std::string readFile(const fs::path& p)
{
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void writeFile(const fs::path& p, const std::string& content)
{
    std::ofstream out(p, std::ios::trunc);
    out << content;
}

bool hasSelFiles()
{
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(selLogDir, ec))
    {
        std::string name = e.path().filename();
        if (name.rfind(selLogFilename, 0) == 0 ||
            name.rfind(nextRecordFilename, 0) == 0 || name == "temp")
        {
            return true;
        }
    }
    return false;
}

void cleanSelFiles()
{
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(selLogDir, ec))
    {
        std::string name = e.path().filename();
        if (name.rfind(selLogFilename, 0) == 0 ||
            name.rfind(nextRecordFilename, 0) == 0 || name == "temp")
        {
            fs::remove(e.path(), ec);
        }
    }
}

void writeProc(const char* path, const std::string& content)
{
    std::ofstream out(path);
    out << content;
}

// When /var/log is not writable, enter a private user+mount namespace and
// overlay tmpfs on /var/log and /var/lib so the fixed-path code can run.
// Must be called while the process is still single threaded.
bool privateVarLib = false;

bool enterPrivateFilesystem()
{
    uid_t uid = getuid();
    gid_t gid = getgid();
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
    {
        return false;
    }
    writeProc("/proc/self/setgroups", "deny");
    writeProc("/proc/self/uid_map", "0 " + std::to_string(uid) + " 1\n");
    writeProc("/proc/self/gid_map", "0 " + std::to_string(gid) + " 1\n");
    if (mount("tmpfs", "/var/log", "tmpfs", 0, "mode=0755") != 0)
    {
        return false;
    }
    if (mount("tmpfs", "/var/lib", "tmpfs", 0, "mode=0755") == 0)
    {
        mkdir("/var/lib/ipmi", 0755);
        privateVarLib = true;
    }
    return true;
}

// Answers Properties.Get(SelPolicy) on the settings service name.
class PolicyService
{
  public:
    PolicyService(sd_bus* b, std::string policyValue) :
        bus(b), policy(std::move(policyValue))
    {
        sd_bus_add_filter(bus, nullptr, &PolicyService::onMessage, this);
        sd_bus_request_name(bus, selLogObj, 0);
        worker = std::thread([this] {
            while (!stop)
            {
                int r = sd_bus_process(bus, nullptr);
                if (r <= 0)
                {
                    sd_bus_wait(bus, 20000);
                }
            }
        });
    }
    ~PolicyService()
    {
        stop = true;
        worker.join();
        sd_bus_flush_close_unref(bus);
    }

  private:
    static int onMessage(sd_bus_message* m, void* ud, sd_bus_error*)
    {
        auto* self = static_cast<PolicyService*>(ud);
        const char* member = sd_bus_message_get_member(m);
        if (member == nullptr || std::string(member) != "Get")
        {
            return 0;
        }
        sd_bus_message* r = nullptr;
        sd_bus_message_new_method_return(m, &r);
        sd_bus_message_open_container(r, SD_BUS_TYPE_VARIANT, "s");
        sd_bus_message_append_basic(r, 's', self->policy.c_str());
        sd_bus_message_close_container(r);
        sd_bus_send(nullptr, r, nullptr);
        sd_bus_message_unref(r);
        return 1;
    }

    sd_bus* bus;
    std::string policy;
    std::thread worker;
    std::atomic<bool> stop{false};
};

// Accepts systemd1.Manager.ReloadUnit so clearSelLogFiles() sees a reply.
class SystemdService
{
  public:
    explicit SystemdService(sd_bus* b) : bus(b)
    {
        sd_bus_add_filter(bus, nullptr, &SystemdService::onMessage, nullptr);
        sd_bus_request_name(bus, "org.freedesktop.systemd1", 0);
        worker = std::thread([this] {
            while (!stop)
            {
                int r = sd_bus_process(bus, nullptr);
                if (r <= 0)
                {
                    sd_bus_wait(bus, 20000);
                }
            }
        });
    }
    ~SystemdService()
    {
        stop = true;
        worker.join();
        sd_bus_flush_close_unref(bus);
    }

  private:
    static int onMessage(sd_bus_message* m, void*, sd_bus_error*)
    {
        const char* member = sd_bus_message_get_member(m);
        if (member == nullptr || std::string(member) != "ReloadUnit")
        {
            return 0;
        }
        sd_bus_message* r = nullptr;
        sd_bus_message_new_method_return(m, &r);
        sd_bus_message_append_basic(r, 'o', "/org/freedesktop/systemd1/job/1");
        sd_bus_send(nullptr, r, nullptr);
        sd_bus_message_unref(r);
        return 1;
    }

    sd_bus* bus;
    std::thread worker;
    std::atomic<bool> stop{false};
};

class SelLoggerTest : public ::testing::Test
{
  public:
    static void SetUpTestSuite()
    {
        std::error_code ec;
        writable = access(selLogDir.c_str(), W_OK) == 0;
        if (!writable && enterPrivateFilesystem())
        {
            writable = access(selLogDir.c_str(), W_OK) == 0;
        }
        filesOk = !hasSelFiles();
        (void)ec;
        address = startDaemon();
        if (!address.empty())
        {
            setenv("DBUS_STARTER_BUS_TYPE", "session", 1);
            setenv("DBUS_STARTER_ADDRESS", address.c_str(), 1);
            setenv("DBUS_SESSION_BUS_ADDRESS", address.c_str(), 1);
            setenv("DBUS_SYSTEM_BUS_ADDRESS", address.c_str(), 1);
        }
    }

    static void TearDownTestSuite()
    {
        if (filesOk && writable)
        {
            cleanSelFiles();
        }
        if (daemonPid > 0)
        {
            kill(daemonPid, SIGTERM);
            int status = 0;
            waitpid(daemonPid, &status, 0);
            daemonPid = -1;
        }
    }

  protected:
    void SetUp() override
    {
        if (!filesOk)
        {
            GTEST_SKIP() << "/var/log already holds SEL files";
        }
        cleanSelFiles();
        nextRecordsCache.clear();
    }

    void TearDown() override
    {
        if (filesOk && writable)
        {
            cleanSelFiles();
        }
        nextRecordsCache.clear();
    }

    static std::string startDaemon()
    {
        int fds[2];
        if (pipe(fds) != 0)
        {
            return "";
        }
        daemonPid = fork();
        if (daemonPid < 0)
        {
            close(fds[0]);
            close(fds[1]);
            return "";
        }
        if (daemonPid == 0)
        {
            dup2(fds[1], 1);
            close(fds[0]);
            close(fds[1]);
            execlp("dbus-daemon", "dbus-daemon", "--session", "--nofork",
                   "--print-address=1", static_cast<char*>(nullptr));
            _exit(127);
        }
        close(fds[1]);
        std::string addr;
        char c = 0;
        while (read(fds[0], &c, 1) == 1 && c != '\n')
        {
            addr.push_back(c);
        }
        close(fds[0]);
        if (addr.empty())
        {
            int status = 0;
            waitpid(daemonPid, &status, 0);
            daemonPid = -1;
        }
        return addr;
    }

    static sd_bus* openBus()
    {
        sd_bus* b = nullptr;
        if (sd_bus_new(&b) < 0)
        {
            return nullptr;
        }
        sd_bus_set_address(b, address.c_str());
        sd_bus_set_bus_client(b, 1);
        if (sd_bus_start(b) < 0)
        {
            sd_bus_unref(b);
            return nullptr;
        }
        return b;
    }

    static inline bool filesOk = false;
    static inline bool writable = false;
    static inline pid_t daemonPid = -1;
    static inline std::string address;
};

// ── getSELLogFiles ──────────────────────────────────────────────────────────

TEST_F(SelLoggerTest, GetSelLogFilesReturnsFalseWhenNoFiles)
{
    std::vector<fs::path> files;
    EXPECT_FALSE(getSELLogFiles(files));
    EXPECT_TRUE(files.empty());
}

TEST_F(SelLoggerTest, GetSelLogFilesSortsNewestFirstAndIgnoresOthers)
{
    REQUIRE_WRITABLE();
    writeFile(selLogDir / "ipmi_sel.2", "");
    writeFile(selLogDir / "ipmi_sel", "");
    writeFile(selLogDir / "ipmi_sel.1", "");
    std::vector<fs::path> files;
    ASSERT_TRUE(getSELLogFiles(files));
    ASSERT_EQ(files.size(), 3u);
    EXPECT_EQ(files[0], selLogDir / "ipmi_sel");
    EXPECT_EQ(files[1], selLogDir / "ipmi_sel.1");
    EXPECT_EQ(files[2], selLogDir / "ipmi_sel.2");
}

// ── record ID cache ─────────────────────────────────────────────────────────

TEST_F(SelLoggerTest, InitializeRecordIdCreatesBackupFileWithOne)
{
    REQUIRE_WRITABLE();
    initializeRecordId();
    EXPECT_EQ(readFile(selLogDir / nextRecordFilename), "1\n");
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{1});
}

TEST_F(SelLoggerTest, InitializeRecordIdLoadsExistingBackup)
{
    REQUIRE_WRITABLE();
    writeFile(selLogDir / nextRecordFilename, "5\n7\n");
    initializeRecordId();
    EXPECT_EQ(nextRecordsCache, (std::vector<uint16_t>{5, 7}));
}

TEST_F(SelLoggerTest, GetNewRecordIdAdvancesSingleEntryCache)
{
    nextRecordsCache = {3};
    EXPECT_EQ(getNewRecordId(), 3);
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{4});
    if (writable)
    {
        EXPECT_EQ(readFile(selLogDir / nextRecordFilename), "4\n");
    }
}

TEST_F(SelLoggerTest, GetNewRecordIdReusesDeletedIdsFirst)
{
    nextRecordsCache = {2, 9};
    EXPECT_EQ(getNewRecordId(), 9);
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{2});
    if (writable)
    {
        EXPECT_EQ(readFile(selLogDir / nextRecordFilename), "2\n");
    }
}

TEST_F(SelLoggerTest, GetNewRecordIdReportsFullSel)
{
    nextRecordsCache = {selInvalidRecID};
    EXPECT_EQ(getNewRecordId(), selInvalidRecID);
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{selInvalidRecID});
}

TEST_F(SelLoggerTest, BackupCacheToFileWritesOneIdPerLine)
{
    REQUIRE_WRITABLE();
    nextRecordsCache = {10, 20, 30};
    backupCacheToFile();
    EXPECT_EQ(readFile(selLogDir / nextRecordFilename), "10\n20\n30\n");
}

// ── delete ──────────────────────────────────────────────────────────────────

TEST_F(SelLoggerTest, DeleteTargetRecordWithoutLogFilesReturnsFalse)
{
    EXPECT_FALSE(selDeleteTargetRecord(1));
}

TEST_F(SelLoggerTest, DeleteTargetRecordRemovesOnlyMatchingLine)
{
    REQUIRE_WRITABLE();
    writeFile(selLogDir / selLogFilename,
              "2024-01-01T00:00:00 1,first\n"
              "2024-01-01T00:00:01 2,second\n"
              "2024-01-01T00:00:02 3,third\n");
    EXPECT_TRUE(selDeleteTargetRecord(2));
    EXPECT_EQ(readFile(selLogDir / selLogFilename),
              "2024-01-01T00:00:00 1,first\n"
              "2024-01-01T00:00:02 3,third\n");
    EXPECT_FALSE(fs::exists(selLogDir / "temp"));
}

TEST_F(SelLoggerTest, DeleteTargetRecordUnknownIdLeavesFileUntouched)
{
    REQUIRE_WRITABLE();
    const std::string content = "2024-01-01T00:00:00 1,first\n";
    writeFile(selLogDir / selLogFilename, content);
    EXPECT_FALSE(selDeleteTargetRecord(42));
    EXPECT_EQ(readFile(selLogDir / selLogFilename), content);
}

TEST_F(SelLoggerTest, DeleteTargetRecordSearchesRotatedFiles)
{
    REQUIRE_WRITABLE();
    const std::string newest =
        "2024-01-01T00:00:00 3,c\n2024-01-01T00:00:01 4,d\n";
    writeFile(selLogDir / selLogFilename, newest);
    writeFile(selLogDir / "ipmi_sel.1",
              "2023-01-01T00:00:00 1,a\n2023-01-01T00:00:01 2,b\n");
    EXPECT_TRUE(selDeleteTargetRecord(1));
    EXPECT_EQ(readFile(selLogDir / selLogFilename), newest);
    EXPECT_EQ(readFile(selLogDir / "ipmi_sel.1"), "2023-01-01T00:00:01 2,b\n");
}

TEST_F(SelLoggerTest, DeleteRecordCachesIdAndPreservesWriteTime)
{
    REQUIRE_WRITABLE();
    writeFile(selLogDir / selLogFilename,
              "2024-01-01T00:00:00 1,a\n2024-01-01T00:00:01 2,b\n");
    fs::last_write_time(selLogDir / selLogFilename,
                        fs::file_time_type::clock::now() -
                            std::chrono::hours(2));
    auto before = fs::last_write_time(selLogDir / selLogFilename);
    nextRecordsCache = {3};
    EXPECT_EQ(selDeleteRecord(2), 2);
    EXPECT_EQ(nextRecordsCache, (std::vector<uint16_t>{3, 2}));
    EXPECT_EQ(readFile(selLogDir / nextRecordFilename), "2\n");
    EXPECT_EQ(fs::last_write_time(selLogDir / selLogFilename), before);
    EXPECT_EQ(readFile(selLogDir / selLogFilename),
              "2024-01-01T00:00:00 1,a\n");
}

TEST_F(SelLoggerTest, DeleteRecordUnknownIdReturnsInvalid)
{
    REQUIRE_WRITABLE();
    writeFile(selLogDir / selLogFilename, "2024-01-01T00:00:00 1,a\n");
    nextRecordsCache = {2};
    EXPECT_EQ(selDeleteRecord(77), selInvalidRecID);
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{2});
}

TEST_F(SelLoggerTest, DeleteRecordWithoutLogFileThrows)
{
    EXPECT_THROW(selDeleteRecord(1), fs::filesystem_error);
}

// ── clear ───────────────────────────────────────────────────────────────────

TEST_F(SelLoggerTest, ClearSelLogFilesRemovesLogsAndResetsRecordIds)
{
    REQUIRE_WRITABLE();
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    writeFile(selLogDir / selLogFilename, "2024-01-01T00:00:00 1,a\n");
    writeFile(selLogDir / "ipmi_sel.1", "2023-01-01T00:00:00 2,b\n");
    nextRecordsCache = {8, 9};
    clearSelLogFiles();
    EXPECT_FALSE(fs::exists(selLogDir / selLogFilename));
    EXPECT_FALSE(fs::exists(selLogDir / "ipmi_sel.1"));
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{1});
    EXPECT_EQ(readFile(selLogDir / nextRecordFilename), "1\n");
}

// ── system / OEM records ────────────────────────────────────────────────────

TEST_F(SelLoggerTest, ClearSelLogFilesWithoutLogsResetsRecordCache)
{
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    nextRecordsCache = {4, 5};
    clearSelLogFiles();
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{1});
}

TEST_F(SelLoggerTest, AddSystemRecordRejectsOversizedEventData)
{
    std::vector<uint8_t> data(selEvtDataMaxSize + 1, 0);
    EXPECT_THROW(selAddSystemRecord(nullptr, "m", "/p", data, true, 0x20),
                 std::invalid_argument);
}

TEST_F(SelLoggerTest, AddOemRecordRejectsOversizedData)
{
    std::vector<uint8_t> data(selOemDataMaxSize + 1, 0);
    EXPECT_THROW(selAddOemRecord(nullptr, "m", data, 0xC0),
                 std::invalid_argument);
}

TEST_F(SelLoggerTest, AddOemRecordConsumesRecordId)
{
    nextRecordsCache = {5};
    std::vector<uint8_t> data(selOemDataMaxSize, 0xAB);
    EXPECT_EQ(selAddOemRecord(nullptr, "oem", data, 0xC0), 5);
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{6});
}

TEST_F(SelLoggerTest, AddOemRecordReportsFullSel)
{
    nextRecordsCache = {selInvalidRecID};
    EXPECT_EQ(selAddOemRecord(nullptr, "oem", {1, 2}, 0xC1), selInvalidRecID);
}

TEST_F(SelLoggerTest, AddSystemRecordConsumesRecordIdAndCallsPef)
{
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    boost::asio::io_context io;
    auto conn = std::make_shared<sdbusplus::asio::connection>(io);
    nextRecordsCache = {5};
    std::vector<uint8_t> data{1, 2, 3};
    EXPECT_EQ(selAddSystemRecord(conn, "msg",
                                 "/xyz/openbmc_project/sensors/temperature/t0",
                                 data, true, 0x20),
              5);
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{6});
}

TEST_F(SelLoggerTest, AddSystemRecordDeassertUsesNextCachedId)
{
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    boost::asio::io_context io;
    auto conn = std::make_shared<sdbusplus::asio::connection>(io);
    nextRecordsCache = {9, 11};
    std::vector<uint8_t> data{0, 0, 0};
    EXPECT_EQ(selAddSystemRecord(conn, "msg",
                                 "/xyz/openbmc_project/sensors/voltage/v0",
                                 data, false, 0x20),
              11);
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{9});
}

TEST_F(SelLoggerTest, SaveClearSelTimestampCreatesMarkerWhenDirExists)
{
    struct stat st{};
    if (stat("/var/lib/ipmi", &st) != 0)
    {
        GTEST_SKIP() << "/var/lib/ipmi is not available";
    }
    saveClearSelTimestamp();
    EXPECT_EQ(access("/var/lib/ipmi/sel_erase_time", F_OK), 0);
}

TEST_F(SelLoggerTest, DeleteRecordThenGetNewRecordIdReusesIt)
{
    REQUIRE_WRITABLE();
    writeFile(selLogDir / selLogFilename,
              "2024-01-01T00:00:00 1,a\n2024-01-01T00:00:01 2,b\n"
              "2024-01-01T00:00:02 3,c\n");
    nextRecordsCache = {4};
    ASSERT_EQ(selDeleteRecord(2), 2);
    EXPECT_EQ(getNewRecordId(), 2);
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{4});
}

TEST_F(SelLoggerTest, DeleteTargetRecordFirstAndLastLines)
{
    REQUIRE_WRITABLE();
    writeFile(selLogDir / selLogFilename,
              "2024-01-01T00:00:00 1,a\n2024-01-01T00:00:01 2,b\n");
    EXPECT_TRUE(selDeleteTargetRecord(1));
    EXPECT_EQ(readFile(selLogDir / selLogFilename),
              "2024-01-01T00:00:01 2,b\n");
    EXPECT_TRUE(selDeleteTargetRecord(2));
    EXPECT_EQ(readFile(selLogDir / selLogFilename), "");
}

TEST_F(SelLoggerTest, AddSystemRecordWithUnknownSensorTypePathStillGetsId)
{
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    boost::asio::io_context io;
    auto conn = std::make_shared<sdbusplus::asio::connection>(io);
    nextRecordsCache = {7};
    std::vector<uint8_t> data{1, 2, 3};
    EXPECT_EQ(selAddSystemRecord(conn, "msg",
                                 "/xyz/openbmc_project/sensors/nosuchkind/x",
                                 data, true, 0x20),
              7);
}

TEST_F(SelLoggerTest, SaveClearSelTimestampWithoutDirectoryDoesNotCreateFile)
{
    if (!privateVarLib)
    {
        GTEST_SKIP() << "needs the private /var/lib overlay";
    }
    unlink("/var/lib/ipmi/sel_erase_time");
    ASSERT_EQ(rmdir("/var/lib/ipmi"), 0);
    saveClearSelTimestamp();
    EXPECT_NE(access("/var/lib/ipmi/sel_erase_time", F_OK), 0);
    mkdir("/var/lib/ipmi", 0755);
}

TEST_F(SelLoggerTest, DeleteTargetRecordWithUnreadableLogFileReturnsFalse)
{
    REQUIRE_WRITABLE();
    std::error_code ec;
    fs::create_symlink("/nonexistent/ipmi_sel_target", selLogDir / "ipmi_sel.1",
                       ec);
    ASSERT_FALSE(ec);
    EXPECT_FALSE(selDeleteTargetRecord(1));
}

TEST_F(SelLoggerTest, ClearSelLogFilesSucceedsWhenSystemdAcceptsReload)
{
    REQUIRE_WRITABLE();
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    SystemdService svc(openBus());
    writeFile(selLogDir / selLogFilename, "2024-01-01T00:00:00 1,a\n");
    nextRecordsCache = {3, 4};
    clearSelLogFiles();
    EXPECT_FALSE(fs::exists(selLogDir / selLogFilename));
    EXPECT_EQ(nextRecordsCache, std::vector<uint16_t>{1});
}

// ── SEL policy and entry count ──────────────────────────────────────────────

TEST_F(SelLoggerTest, GetEntryCountSumsLinesAcrossLogFiles)
{
    REQUIRE_WRITABLE();
    writeFile(selLogDir / selLogFilename, "a\nb\nc\n");
    writeFile(selLogDir / "ipmi_sel.1", "d\ne\n");
    EXPECT_EQ(getEntryCount(), 5);
}

TEST_F(SelLoggerTest, GetEntryCountIsZeroWithoutLogFiles)
{
    EXPECT_EQ(getEntryCount(), 0);
}

TEST_F(SelLoggerTest, LinearSelPolicyIsDetected)
{
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    PolicyService svc(openBus(),
                      "xyz.openbmc_project.Logging.Settings.Policy.Linear");
    EXPECT_TRUE(isLinearSELPolicy());
}

TEST_F(SelLoggerTest, CircularSelPolicyIsNotLinear)
{
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    PolicyService svc(openBus(),
                      "xyz.openbmc_project.Logging.Settings.Policy.Circular");
    EXPECT_FALSE(isLinearSELPolicy());
}

TEST_F(SelLoggerTest, MissingSettingsServiceMeansNotLinear)
{
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    EXPECT_FALSE(isLinearSELPolicy());
}

// ── main() run in a forked child ────────────────────────────────────────────

// Calls a method on the IPMI SEL object, retrying until the forked service
// has claimed its name and entered its event loop.
sd_bus_message* callSel(sd_bus* bus, const char* member,
                        const std::function<void(sd_bus_message*)>& build)
{
    for (int attempt = 0; attempt < 500; ++attempt)
    {
        sd_bus_message* m = nullptr;
        if (sd_bus_message_new_method_call(bus, &m, ipmiSelObject, ipmiSelPath,
                                           ipmiSelAddInterface, member) < 0)
        {
            return nullptr;
        }
        build(m);
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message* reply = nullptr;
        int r = sd_bus_call(bus, m, 0, &err, &reply);
        sd_bus_message_unref(m);
        sd_bus_error_free(&err);
        if (r >= 0)
        {
            return reply;
        }
        usleep(20000);
    }
    return nullptr;
}

TEST_F(SelLoggerTest, MainServiceExposesClearAndOemMethods)
{
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    fflush(nullptr);
    pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0)
    {
        signal(SIGTERM, [](int) { exit(0); });
        sel_logger_main(0, nullptr);
        exit(0);
    }

    sd_bus* bus = openBus();
    ASSERT_NE(bus, nullptr);

    sd_bus_message* clearReply = callSel(bus, "Clear", [](sd_bus_message*) {});
    EXPECT_NE(clearReply, nullptr);
    sd_bus_message_unref(clearReply);

    std::vector<uint16_t> ids;
    for (int i = 0; i < 2; ++i)
    {
        sd_bus_message* reply =
            callSel(bus, "IpmiSelAddOem", [](sd_bus_message* m) {
                const uint8_t bytes[2] = {1, 2};
                sd_bus_message_append(m, "s", "oem");
                sd_bus_message_append_array(m, 'y', bytes, sizeof(bytes));
                sd_bus_message_append(m, "y", 0xC0);
            });
        ASSERT_NE(reply, nullptr);
        uint16_t id = 0;
        EXPECT_GE(sd_bus_message_read(reply, "q", &id), 0);
        ids.push_back(id);
        sd_bus_message_unref(reply);
    }
    EXPECT_EQ(ids, (std::vector<uint16_t>{1, 2}));

    sd_bus_flush_close_unref(bus);
    kill(child, SIGTERM);
    int status = 0;
    waitpid(child, &status, 0);
    EXPECT_TRUE(WIFEXITED(status));
}

TEST_F(SelLoggerTest, MainServiceHandlesIpmiSelAddAndDelete)
{
    REQUIRE_WRITABLE();
    if (address.empty())
    {
        GTEST_SKIP() << "private dbus-daemon is not available";
    }
    writeFile(selLogDir / selLogFilename,
              "2024-01-01T00:00:00 1,a\n2024-01-01T00:00:01 2,b\n");
    fflush(nullptr);
    pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0)
    {
        signal(SIGTERM, [](int) { exit(0); });
        sel_logger_main(0, nullptr);
        exit(0);
    }

    sd_bus* bus = openBus();
    ASSERT_NE(bus, nullptr);

    sd_bus_message* addReply =
        callSel(bus, "IpmiSelAdd", [](sd_bus_message* m) {
            const uint8_t bytes[3] = {1, 2, 3};
            sd_bus_message_append(
                m, "ss", "msg", "/xyz/openbmc_project/sensors/temperature/t0");
            sd_bus_message_append_array(m, 'y', bytes, sizeof(bytes));
            sd_bus_message_append(m, "bq", 1, 0x20);
        });
    ASSERT_NE(addReply, nullptr);
    uint16_t id = 0;
    EXPECT_GE(sd_bus_message_read(addReply, "q", &id), 0);
    EXPECT_GE(id, 1);
    sd_bus_message_unref(addReply);

    sd_bus_message* delReply =
        callSel(bus, "IpmiSelDelete",
                [](sd_bus_message* m) { sd_bus_message_append(m, "q", 2); });
    ASSERT_NE(delReply, nullptr);
    uint16_t deleted = 0;
    EXPECT_GE(sd_bus_message_read(delReply, "q", &deleted), 0);
    EXPECT_EQ(deleted, 2);
    sd_bus_message_unref(delReply);

    sd_bus_flush_close_unref(bus);
    kill(child, SIGTERM);
    int status = 0;
    waitpid(child, &status, 0);
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(readFile(selLogDir / selLogFilename),
              "2024-01-01T00:00:00 1,a\n");
}

} // namespace
