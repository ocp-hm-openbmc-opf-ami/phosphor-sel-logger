// Tests for the D-Bus signal monitors in include/*_event_monitor.hpp and
// doPefTask() in include/sel_logger.hpp.
//
// A private dbus-daemon is spawned for the suite (tests are skipped when it
// is unavailable). A helper thread owns a second connection that emits the
// signals and answers the follow-up method calls (GetAll/Get, Ipmi execute,
// doPefTask). selAddSystemRecord(), normally defined in src/sel_logger.cpp,
// is replaced by a recording template so the logged SEL data can be checked.
#include <signal.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-journal.h>
#include <unistd.h>

#include <boost/asio/io_context.hpp>
#include <boost/container/flat_map.hpp>
#include <boost/container/flat_set.hpp>
#include <intel-ipmi-oem/sdrutils.hpp>
#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/asio/object_server.hpp>
#include <sel_logger.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <variant>
#include <vector>

struct SelRecord
{
    std::string message;
    std::string path;
    std::vector<uint8_t> selData;
    bool assert;
    uint16_t genId;
};

static std::vector<SelRecord>& recorded()
{
    static std::vector<SelRecord> records;
    return records;
}

template <typename... T>
static uint16_t selAddSystemRecord(
    std::shared_ptr<sdbusplus::asio::connection>, const std::string& message,
    const std::string& path, const std::vector<uint8_t>& selData,
    const bool& assert, const uint16_t& genId, T&&...)
{
    recorded().push_back({message, path, selData, assert, genId});
    return 1;
}

// threshold_alarm_event_monitor.hpp depends on threshold_event_monitor.hpp
// clang-format off
#include <crash_event_monitor.hpp>
#include <host_error_event_monitor.hpp>
#include <pulse_event_monitor.hpp>
#include <threshold_event_monitor.hpp>
#include <threshold_alarm_event_monitor.hpp>
#include <watchdog_event_monitor.hpp>
// clang-format on

#ifdef FAIL
#undef FAIL
#endif
#ifdef ERROR
#undef ERROR
#endif

#include <gtest/gtest.h>

namespace
{

struct Var
{
    char type = 'd';
    double d = 0;
    int64_t x = 0;
    uint64_t t = 0;
    bool b = false;
    std::string s;

    static Var D(double v)
    {
        Var r;
        r.type = 'd';
        r.d = v;
        return r;
    }
    static Var X(int64_t v)
    {
        Var r;
        r.type = 'x';
        r.x = v;
        return r;
    }
    static Var T(uint64_t v)
    {
        Var r;
        r.type = 't';
        r.t = v;
        return r;
    }
    static Var B(bool v)
    {
        Var r;
        r.type = 'b';
        r.b = v;
        return r;
    }
    static Var S(std::string v)
    {
        Var r;
        r.type = 's';
        r.s = std::move(v);
        return r;
    }
};

using Props = std::vector<std::pair<std::string, Var>>;

void appendVariant(sd_bus_message* m, const Var& v)
{
    char sig[2] = {v.type, 0};
    sd_bus_message_open_container(m, SD_BUS_TYPE_VARIANT, sig);
    switch (v.type)
    {
        case 'd':
            sd_bus_message_append_basic(m, 'd', &v.d);
            break;
        case 'x':
            sd_bus_message_append_basic(m, 'x', &v.x);
            break;
        case 't':
            sd_bus_message_append_basic(m, 't', &v.t);
            break;
        case 'b':
        {
            int bi = v.b ? 1 : 0;
            sd_bus_message_append_basic(m, 'b', &bi);
            break;
        }
        default:
            sd_bus_message_append_basic(m, 's', v.s.c_str());
            break;
    }
    sd_bus_message_close_container(m);
}

void appendDict(sd_bus_message* m, const Props& props)
{
    sd_bus_message_open_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
    for (const auto& [name, var] : props)
    {
        sd_bus_message_open_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv");
        sd_bus_message_append_basic(m, 's', name.c_str());
        appendVariant(m, var);
        sd_bus_message_close_container(m);
    }
    sd_bus_message_close_container(m);
}

struct CreateCall
{
    std::string message;
    std::string level;
    std::map<std::string, std::string> data;
};

struct PefCall
{
    uint16_t recordId;
    uint8_t sensorType;
    uint8_t sensorNum;
    uint8_t eventType;
    uint8_t d0;
    uint8_t d1;
    uint8_t d2;
    uint16_t genId;
    std::string message;
};

// Second D-Bus peer running in its own thread. It emits signals on request
// and answers the method calls made by the monitors under test.
class Service
{
  public:
    explicit Service(sd_bus* b) : bus(b)
    {
        sd_bus_add_filter(bus, nullptr, &Service::onMessage, this);
        sd_bus_request_name(bus, "xyz.openbmc_project.Ipmi.Host", 0);
        sd_bus_request_name(bus, "xyz.openbmc_project.pef.alerting", 0);
        sd_bus_request_name(bus, "xyz.openbmc_project.Logging", 0);
        worker = std::thread([this] {
            while (!stop)
            {
                int r = 0;
                {
                    std::lock_guard<std::mutex> lock(mtx);
                    r = sd_bus_process(bus, nullptr);
                }
                if (r <= 0)
                {
                    sd_bus_wait(bus, 20000);
                }
            }
        });
    }

    ~Service()
    {
        stop = true;
        worker.join();
        sd_bus_flush_close_unref(bus);
    }

    void emitSignal(const std::string& path, const std::string& iface,
                    const std::string& member,
                    const std::function<void(sd_bus_message*)>& build)
    {
        std::lock_guard<std::mutex> lock(mtx);
        sd_bus_message* m = nullptr;
        ASSERT_GE(sd_bus_message_new_signal(bus, &m, path.c_str(),
                                            iface.c_str(), member.c_str()),
                  0);
        build(m);
        ASSERT_GE(sd_bus_send(bus, m, nullptr), 0);
        sd_bus_message_unref(m);
    }

    void setGetAll(const std::string& path, Props props)
    {
        std::lock_guard<std::mutex> lock(mtx);
        getAll[path] = std::move(props);
    }
    void setGet(const std::string& path, Props props)
    {
        std::lock_guard<std::mutex> lock(mtx);
        get[path] = std::move(props);
    }
    void failGetAll(const std::string& path)
    {
        std::lock_guard<std::mutex> lock(mtx);
        getAll.erase(path);
    }
    void setIpmiByte(uint8_t v)
    {
        std::lock_guard<std::mutex> lock(mtx);
        ipmiByte = v;
    }
    void setPefFail(bool v)
    {
        std::lock_guard<std::mutex> lock(mtx);
        pefFail = v;
    }
    std::vector<PefCall> pefCalls()
    {
        std::lock_guard<std::mutex> lock(mtx);
        return pef;
    }
    void setCreateFail(bool v)
    {
        std::lock_guard<std::mutex> lock(mtx);
        createFail = v;
    }
    std::vector<CreateCall> createCalls()
    {
        std::lock_guard<std::mutex> lock(mtx);
        return creates;
    }

  private:
    static int onMessage(sd_bus_message* m, void* ud, sd_bus_error*)
    {
        return static_cast<Service*>(ud)->handle(m);
    }

    int handle(sd_bus_message* m)
    {
        uint8_t msgType = 0;
        if (sd_bus_message_get_type(m, &msgType) < 0 ||
            msgType != SD_BUS_MESSAGE_METHOD_CALL)
        {
            return 0;
        }
        std::string iface = sd_bus_message_get_interface(m)
                                ? sd_bus_message_get_interface(m)
                                : "";
        std::string member =
            sd_bus_message_get_member(m) ? sd_bus_message_get_member(m) : "";
        std::string path =
            sd_bus_message_get_path(m) ? sd_bus_message_get_path(m) : "";

        if (iface == "org.freedesktop.DBus.Properties" && member == "GetAll")
        {
            auto it = getAll.find(path);
            if (it == getAll.end())
            {
                return fail(m);
            }
            sd_bus_message* r = nullptr;
            sd_bus_message_new_method_return(m, &r);
            appendDict(r, it->second);
            sd_bus_send(nullptr, r, nullptr);
            sd_bus_message_unref(r);
            return 1;
        }
        if (iface == "org.freedesktop.DBus.Properties" && member == "Get")
        {
            const char* i = nullptr;
            const char* p = nullptr;
            if (sd_bus_message_read(m, "ss", &i, &p) < 0)
            {
                return fail(m);
            }
            auto it = get.find(path);
            if (it == get.end())
            {
                return fail(m);
            }
            for (const auto& [name, var] : it->second)
            {
                if (name == p)
                {
                    sd_bus_message* r = nullptr;
                    sd_bus_message_new_method_return(m, &r);
                    appendVariant(r, var);
                    sd_bus_send(nullptr, r, nullptr);
                    sd_bus_message_unref(r);
                    return 1;
                }
            }
            return fail(m);
        }
        if (iface == "xyz.openbmc_project.Ipmi.Server" && member == "execute")
        {
            sd_bus_message* r = nullptr;
            sd_bus_message_new_method_return(m, &r);
            sd_bus_message_open_container(r, SD_BUS_TYPE_STRUCT, "yyyyay");
            uint8_t zero = 0;
            sd_bus_message_append_basic(r, 'y', &zero);
            sd_bus_message_append_basic(r, 'y', &zero);
            sd_bus_message_append_basic(r, 'y', &zero);
            sd_bus_message_append_basic(r, 'y', &zero);
            sd_bus_message_append_array(r, 'y', &ipmiByte, 1);
            sd_bus_message_close_container(r);
            sd_bus_send(nullptr, r, nullptr);
            sd_bus_message_unref(r);
            return 1;
        }
        if (iface == "xyz.openbmc_project.Logging.Create" && member == "Create")
        {
            const char* msg = nullptr;
            const char* lvl = nullptr;
            if (sd_bus_message_read(m, "ss", &msg, &lvl) < 0 ||
                sd_bus_message_enter_container(m, 'a', "{ss}") < 0)
            {
                return fail(m);
            }
            CreateCall c;
            c.message = msg;
            c.level = lvl;
            const char* k = nullptr;
            const char* v = nullptr;
            while (sd_bus_message_read(m, "{ss}", &k, &v) > 0)
            {
                c.data[k] = v;
            }
            sd_bus_message_exit_container(m);
            creates.push_back(c);
            if (createFail)
            {
                return fail(m);
            }
            sd_bus_message* r = nullptr;
            sd_bus_message_new_method_return(m, &r);
            sd_bus_send(nullptr, r, nullptr);
            sd_bus_message_unref(r);
            return 1;
        }
        if (iface == "xyz.openbmc_project.pef.pefTask" && member == "doPefTask")
        {
            PefCall c{};
            const char* msg = nullptr;
            if (sd_bus_message_read(m, "qyyyyyyqs", &c.recordId, &c.sensorType,
                                    &c.sensorNum, &c.eventType, &c.d0, &c.d1,
                                    &c.d2, &c.genId, &msg) < 0)
            {
                return fail(m);
            }
            c.message = msg;
            pef.push_back(c);
            if (pefFail)
            {
                return fail(m);
            }
            sd_bus_message* r = nullptr;
            sd_bus_message_new_method_return(m, &r);
            sd_bus_send(nullptr, r, nullptr);
            sd_bus_message_unref(r);
            return 1;
        }
        return 0;
    }

    static int fail(sd_bus_message* m)
    {
        sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.Failed",
                                   "scripted failure");
        return 1;
    }

    sd_bus* bus;
    std::thread worker;
    std::atomic<bool> stop{false};
    std::mutex mtx;
    std::map<std::string, Props> getAll;
    std::map<std::string, Props> get;
    uint8_t ipmiByte = 0;
    bool pefFail = false;
    bool createFail = false;
    std::vector<PefCall> pef;
    std::vector<CreateCall> creates;
};

sd_bus* openBus(const std::string& address)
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

class MonitorTest : public ::testing::Test
{
  public:
    static void SetUpTestSuite()
    {
        std::string address = startDaemon();
        if (address.empty())
        {
            return;
        }
        setenv("DBUS_STARTER_BUS_TYPE", "session", 1);
        setenv("DBUS_STARTER_ADDRESS", address.c_str(), 1);
        setenv("DBUS_SESSION_BUS_ADDRESS", address.c_str(), 1);
        setenv("DBUS_SYSTEM_BUS_ADDRESS", address.c_str(), 1);

        sd_bus* svcBus = openBus(address);
        sd_bus* monBus = openBus(address);
        if (svcBus == nullptr || monBus == nullptr)
        {
            if (svcBus != nullptr)
            {
                sd_bus_flush_close_unref(svcBus);
            }
            if (monBus != nullptr)
            {
                sd_bus_flush_close_unref(monBus);
            }
            stopDaemon();
            return;
        }
        service = std::make_unique<Service>(svcBus);
        io = std::make_unique<boost::asio::io_context>();
        conn = std::make_shared<sdbusplus::asio::connection>(*io, monBus);
        thresholdMatch = std::make_unique<sdbusplus::bus::match_t>(
            startThresholdAssertMonitor(conn));
        watchdogMatch = std::make_unique<sdbusplus::bus::match_t>(
            startWatchdogEventMonitor(conn));
        pulseMatch = std::make_unique<sdbusplus::bus::match_t>(
            startPulseEventMonitor(conn));
        startHostErrorEventMonitor(conn);
        startThresholdAlarmMonitor(conn);
        crashMatch = std::make_unique<sdbusplus::bus::match_t>(
            crashErrorEventMonitor(conn));
        wdtDirectMatch = std::make_unique<sdbusplus::bus::match_t>(
            static_cast<sdbusplus::bus_t&>(*conn),
            "type='signal',interface='xyz.test.Direct'",
            [](sdbusplus::message_t& msg) {
                bool on = std::string(msg.get_member()) == "TestWdtDirectOn";
                sendWatchdogEventLog(conn, msg, on, std::nullopt);
            });
        ready = true;
    }

    static void TearDownTestSuite()
    {
        thresholdMatch.reset();
        watchdogMatch.reset();
        pulseMatch.reset();
        crashMatch.reset();
        wdtDirectMatch.reset();
        for (auto& kv : hostErrorMatches)
        {
            kv.second.reset();
        }
        for (auto& kv : matchers)
        {
            kv.second.reset();
        }
        conn.reset();
        io.reset();
        service.reset();
        stopDaemon();
        ready = false;
    }

  protected:
    void SetUp() override
    {
        if (!ready)
        {
            GTEST_SKIP() << "private dbus-daemon is not available";
        }
        recorded().clear();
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
        std::string address;
        char c = 0;
        while (read(fds[0], &c, 1) == 1 && c != '\n')
        {
            address.push_back(c);
        }
        close(fds[0]);
        if (address.empty())
        {
            stopDaemon();
        }
        return address;
    }

    static void stopDaemon()
    {
        if (daemonPid > 0)
        {
            kill(daemonPid, SIGTERM);
            int status = 0;
            waitpid(daemonPid, &status, 0);
            daemonPid = -1;
        }
    }

    template <typename Pred>
    static bool pumpUntil(Pred pred)
    {
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (!pred() && std::chrono::steady_clock::now() < end)
        {
            if (io->stopped())
            {
                io->restart();
            }
            io->run_one_for(std::chrono::milliseconds(50));
        }
        return pred();
    }

    static std::string uniquePath(const std::string& prefix)
    {
        return prefix + std::to_string(++counter);
    }

    static void emitThreshold(const std::string& path, const std::string& name,
                              const std::string& event, bool assert,
                              double value)
    {
        service->emitSignal(
            path, "xyz.openbmc_project.Sensor.Threshold.Critical",
            "ThresholdAsserted", [&](sd_bus_message* m) {
                sd_bus_message_append(
                    m, "sssbd", name.c_str(),
                    "xyz.openbmc_project.Sensor.Threshold.Critical",
                    event.c_str(), assert ? 1 : 0, value);
            });
    }

    static void emitWatchdog(const std::string& path, const std::string& action)
    {
        service->emitSignal(path, "xyz.openbmc_project.Watchdog", "Timeout",
                            [&](sd_bus_message* m) {
                                sd_bus_message_append(m, "s", action.c_str());
                            });
    }

    static void emitJobRemoved(const std::string& unit,
                               const std::string& result)
    {
        service->emitSignal(
            "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
            "JobRemoved", [&](sd_bus_message* m) {
                sd_bus_message_append(m, "uoss", 1u,
                                      "/org/freedesktop/systemd1/job/1",
                                      unit.c_str(), result.c_str());
            });
    }

    static void emitPropsChanged(const std::string& path,
                                 const std::string& iface, const Props& props)
    {
        service->emitSignal(
            path, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            [&](sd_bus_message* m) {
                sd_bus_message_append(m, "s", iface.c_str());
                appendDict(m, props);
                sd_bus_message_open_container(m, SD_BUS_TYPE_ARRAY, "s");
                sd_bus_message_close_container(m);
            });
    }

    static void configureSensor(const std::string& path, double maxV,
                                double minV, Props thresholds,
                                std::optional<Var> scale = std::nullopt)
    {
        Props all = {{"MaxValue", Var::D(maxV)}, {"MinValue", Var::D(minV)}};
        if (scale)
        {
            all.emplace_back("Scale", *scale);
        }
        service->setGetAll(path, all);
        service->setGet(path, std::move(thresholds));
    }

    // Signals ordering is preserved on the bus, so once the sentinel record
    // shows up everything emitted before it has been processed.
    static std::vector<SelRecord> settle()
    {
        std::string sentinel = uniquePath("/test/sentinel/");
        configureSensor(sentinel, 100, 0, {{"WarningLow", Var::D(5)}});
        emitThreshold(sentinel, "sentinel", "WarningAlarmLow", true, 1.0);
        bool seen = pumpUntil([&] {
            for (const auto& r : recorded())
            {
                if (r.path == sentinel)
                {
                    return true;
                }
            }
            return false;
        });
        EXPECT_TRUE(seen);
        std::vector<SelRecord> out;
        for (const auto& r : recorded())
        {
            if (r.path != sentinel)
            {
                out.push_back(r);
            }
        }
        return out;
    }

    static inline bool ready = false;
    static inline pid_t daemonPid = -1;
    static inline int counter = 0;
    static inline std::unique_ptr<Service> service;
    static inline std::unique_ptr<boost::asio::io_context> io;
    static inline std::shared_ptr<sdbusplus::asio::connection> conn;
    static inline std::unique_ptr<sdbusplus::bus::match_t> thresholdMatch;
    static inline std::unique_ptr<sdbusplus::bus::match_t> watchdogMatch;
    static inline std::unique_ptr<sdbusplus::bus::match_t> pulseMatch;
    static inline std::unique_ptr<sdbusplus::bus::match_t> crashMatch;
    static inline std::unique_ptr<sdbusplus::bus::match_t> wdtDirectMatch;
};

// ── threshold monitor ───────────────────────────────────────────────────────

struct ThresholdCase
{
    const char* alarm;
    const char* threshold;
    uint8_t offset;
    const char* messageId;
};

const ThresholdCase thresholdCases[] = {
    {"CriticalAlarmLow", "CriticalLow", 0x02,
     "SensorThresholdCriticalLowGoingLow"},
    {"WarningAlarmLow", "WarningLow", 0x00,
     "SensorThresholdWarningLowGoingLow"},
    {"WarningAlarmHigh", "WarningHigh", 0x07,
     "SensorThresholdWarningHighGoingHigh"},
    {"CriticalAlarmHigh", "CriticalHigh", 0x09,
     "SensorThresholdCriticalHighGoingHigh"},
    {"NonRecoverableAlarmLow", "NonRecoverableLow", 0x04,
     "SensorThresholdNonRecoverableLowGoingLow"},
    {"NonRecoverableAlarmHigh", "NonRecoverableHigh", 0x0b,
     "SensorThresholdNonRecoverableHighGoingHigh"},
};

TEST_F(MonitorTest, ThresholdAssertLogsEncodedEventForEachEvent)
{
    for (const auto& tc : thresholdCases)
    {
        std::string path = uniquePath("/test/threshold/assert");
        configureSensor(path, 100, 0, {{tc.threshold, Var::D(50)}});
        emitThreshold(path, "Fan1", tc.alarm, true, 75.0);
        auto recs = settle();
        ASSERT_EQ(recs.size(), 1u) << tc.alarm;
        const auto& r = recs.front();
        EXPECT_EQ(r.path, path);
        EXPECT_TRUE(r.assert);
        EXPECT_EQ(r.genId, selBMCGenID);
        ASSERT_EQ(r.selData.size(), 3u);
        EXPECT_EQ(r.selData[0],
                  tc.offset | thresholdEventDataTriggerReadingByte2 |
                      thresholdEventDataTriggerReadingByte3);
        EXPECT_EQ(r.selData[1], ipmi::getScaledIPMIValue(75.0, 100, 0));
        EXPECT_EQ(r.selData[2], ipmi::getScaledIPMIValue(50.0, 100, 0));
        EXPECT_EQ(r.message,
                  std::string("OpenBMC.0.1.") + tc.messageId + ",Fan1," +
                      std::to_string(75.0) + "," + std::to_string(50.0));
        recorded().clear();
    }
}

TEST_F(MonitorTest, ThresholdDuplicateAssertIsLoggedOnce)
{
    std::string path = uniquePath("/test/threshold/dup");
    configureSensor(path, 100, 0, {{"CriticalHigh", Var::D(90)}});
    emitThreshold(path, "Temp", "CriticalAlarmHigh", true, 95.0);
    emitThreshold(path, "Temp", "CriticalAlarmHigh", true, 96.0);
    auto recs = settle();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_TRUE(recs[0].assert);
}

TEST_F(MonitorTest, ThresholdDeassertWithoutAssertIsIgnored)
{
    std::string path = uniquePath("/test/threshold/deassertonly");
    configureSensor(path, 100, 0, {{"CriticalHigh", Var::D(90)}});
    emitThreshold(path, "Temp", "CriticalAlarmHigh", false, 80.0);
    EXPECT_TRUE(settle().empty());
}

TEST_F(MonitorTest, ThresholdAssertThenDeassertLogsBoth)
{
    std::string path = uniquePath("/test/threshold/pair");
    configureSensor(path, 100, 0, {{"WarningLow", Var::D(10)}});
    emitThreshold(path, "Temp", "WarningAlarmLow", true, 5.0);
    emitThreshold(path, "Temp", "WarningAlarmLow", false, 20.0);
    auto recs = settle();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_TRUE(recs[0].assert);
    EXPECT_FALSE(recs[1].assert);
    EXPECT_EQ(recs[1].selData[1], ipmi::getScaledIPMIValue(20.0, 100, 0));
    EXPECT_EQ(recs[1].message,
              "OpenBMC.0.1.SensorThresholdWarningLowGoingLow,Temp," +
                  std::to_string(20.0) + "," + std::to_string(10.0));
}

TEST_F(MonitorTest, ThresholdSensorValueFailureSkipsLog)
{
    std::string path = uniquePath("/test/threshold/nogetall");
    service->failGetAll(path);
    emitThreshold(path, "Temp", "CriticalAlarmLow", true, 1.0);
    EXPECT_TRUE(settle().empty());
}

TEST_F(MonitorTest, ThresholdValueLookupFailureSkipsLog)
{
    std::string path = uniquePath("/test/threshold/noget");
    configureSensor(path, 100, 0, {});
    emitThreshold(path, "Temp", "CriticalAlarmLow", true, 1.0);
    EXPECT_TRUE(settle().empty());
}

TEST_F(MonitorTest, ThresholdIllegalRangeMarksValuesUnspecified)
{
    std::string path = uniquePath("/test/threshold/badrange");
    configureSensor(path, 0, 10, {{"CriticalLow", Var::D(2)}});
    emitThreshold(path, "Temp", "CriticalAlarmLow", true, 1.0);
    auto recs = settle();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].selData[1], selEvtDataUnspecified);
    EXPECT_EQ(recs[0].selData[2], selEvtDataUnspecified);
}

TEST_F(MonitorTest, ThresholdMissingMinMaxDefaultsToUnspecifiedData)
{
    std::string path = uniquePath("/test/threshold/nominmax");
    service->setGetAll(path, {});
    service->setGet(path, {{"CriticalHigh", Var::X(7)}});
    emitThreshold(path, "Temp", "CriticalAlarmHigh", true, 1.0);
    auto recs = settle();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].selData[1], selEvtDataUnspecified);
    EXPECT_EQ(recs[0].selData[2], selEvtDataUnspecified);
    EXPECT_EQ(recs[0].message,
              "OpenBMC.0.1.SensorThresholdCriticalHighGoingHigh,Temp," +
                  std::to_string(1.0) + "," + std::to_string(7.0));
}

TEST_F(MonitorTest, ThresholdScaleAppliedToIntegerThreshold)
{
    std::string path = uniquePath("/test/threshold/scale");
    configureSensor(path, 100, 0, {{"WarningHigh", Var::X(800)}}, Var::X(-1));
    emitThreshold(path, "Temp", "WarningAlarmHigh", true, 85.0);
    auto recs = settle();
    ASSERT_EQ(recs.size(), 1u);
    double scaled = 800.0 * std::pow(10, -1.0);
    EXPECT_EQ(recs[0].selData[2], ipmi::getScaledIPMIValue(scaled, 100, 0));
    EXPECT_EQ(recs[0].message,
              "OpenBMC.0.1.SensorThresholdWarningHighGoingHigh,Temp," +
                  std::to_string(85.0) + "," + std::to_string(scaled));
}

TEST_F(MonitorTest, ThresholdUnknownEventKeepsOnlyTriggerBits)
{
    std::string path = uniquePath("/test/threshold/unknown");
    configureSensor(path, 100, 0, {{"Bogus", Var::D(1)}});
    emitThreshold(path, "Temp", "BogusAlarm", true, 1.0);
    auto recs = settle();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].selData[0],
              selEvtDataUnspecified | thresholdEventDataTriggerReadingByte2 |
                  thresholdEventDataTriggerReadingByte3);
    EXPECT_EQ(recs[0].message.rfind("OpenBMC.0.1,Temp,", 0), 0u);
}

TEST_F(MonitorTest, ThresholdMalformedSignalIsIgnored)
{
    std::string path = uniquePath("/test/threshold/malformed");
    service->emitSignal(path, "xyz.openbmc_project.Sensor.Threshold.Critical",
                        "ThresholdAsserted", [](sd_bus_message* m) {
                            sd_bus_message_append(m, "s", "only-one-arg");
                        });
    EXPECT_TRUE(settle().empty());
}

TEST_F(MonitorTest, ThresholdDeassertLogsForEveryEventType)
{
    for (const auto& tc : thresholdCases)
    {
        std::string path = uniquePath("/test/threshold/deassertall");
        configureSensor(path, 100, 0, {{tc.threshold, Var::D(50)}});
        emitThreshold(path, "Fan2", tc.alarm, true, 75.0);
        emitThreshold(path, "Fan2", tc.alarm, false, 25.0);
        auto recs = settle();
        ASSERT_EQ(recs.size(), 2u) << tc.alarm;
        EXPECT_TRUE(recs[0].assert) << tc.alarm;
        EXPECT_FALSE(recs[1].assert) << tc.alarm;
        EXPECT_EQ(recs[1].selData[0], recs[0].selData[0]);
        EXPECT_EQ(recs[1].selData[1], ipmi::getScaledIPMIValue(25.0, 100, 0));
        EXPECT_NE(recs[1].message.find(tc.messageId), std::string::npos)
            << tc.alarm;
        recorded().clear();
    }
}

// ── watchdog monitor ────────────────────────────────────────────────────────

Props watchdogProps(const std::string& expire, const std::string& preTimeout,
                    const std::string& timerUse, uint64_t interval)
{
    Props p;
    p.emplace_back("ExpireAction", Var::S(expire));
    p.emplace_back("PreTimeoutInterrupt", Var::S(preTimeout));
    p.emplace_back("CurrentTimerUse", Var::S(timerUse));
    p.emplace_back("Interval", Var::T(interval));
    return p;
}

const std::string wdtAction = "xyz.openbmc_project.State.Watchdog.Action.";
const std::string wdtInterrupt =
    "xyz.openbmc_project.State.Watchdog.Interrupt.";
const std::string wdtUse = "xyz.openbmc_project.State.Watchdog.TimerUse.";

TEST_F(MonitorTest, WatchdogTimeoutLogsMessageAndEventData)
{
    service->setIpmiByte(0x00);
    std::string path = uniquePath("/test/watchdog/basic");
    service->setGetAll(path,
                       watchdogProps(wdtAction + "None", wdtInterrupt + "SMI",
                                     wdtUse + "BIOSPOST", 300000));
    emitWatchdog(path, wdtAction + "PowerOff");
    auto recs = settle();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].path, path);
    EXPECT_TRUE(recs[0].assert);
    EXPECT_EQ(recs[0].genId, selBMCGenID);
    EXPECT_EQ(recs[0].message,
              "BIOSPOST enable watchdog countdown 300 seconds PowerOff "
              "action");
    ASSERT_EQ(recs[0].selData.size(), 3u);
    EXPECT_EQ(recs[0].selData[0], 0x02);
    EXPECT_EQ(recs[0].selData[1], 0x12);
    EXPECT_EQ(recs[0].selData[2], 0xFF);
}

TEST_F(MonitorTest, WatchdogExpireActionsMapToEventOffsets)
{
    service->setIpmiByte(0x00);
    const std::vector<std::pair<std::string, uint8_t>> cases = {
        {"HardReset", 0x01}, {"PowerOff", 0x02}, {"PowerCycle", 0x03},
        {"None", 0x00},      {"Bogus", 0xFF},
    };
    for (const auto& [action, expected] : cases)
    {
        std::string path = uniquePath("/test/watchdog/action");
        service->setGetAll(
            path, watchdogProps(wdtAction + "None", wdtInterrupt + "None",
                                wdtUse + "OSLoad", 1000));
        emitWatchdog(path, wdtAction + action);
        auto recs = settle();
        ASSERT_EQ(recs.size(), 1u) << action;
        EXPECT_EQ(recs[0].selData[0], expected) << action;
        recorded().clear();
    }
}

TEST_F(MonitorTest, WatchdogTimerUseMapsToLowNibble)
{
    service->setIpmiByte(0x00);
    const std::vector<std::pair<std::string, uint8_t>> cases = {
        {"BIOSFRB2", 0x01}, {"BIOSPOST", 0x02}, {"OSLoad", 0x03},
        {"SMSOS", 0x04},    {"OEM", 0x05},      {"Bogus", 0x0F},
    };
    for (const auto& [use, expected] : cases)
    {
        std::string path = uniquePath("/test/watchdog/use");
        service->setGetAll(
            path, watchdogProps(wdtAction + "None", wdtInterrupt + "None",
                                wdtUse + use, 2000));
        emitWatchdog(path, wdtAction + "HardReset");
        auto recs = settle();
        ASSERT_EQ(recs.size(), 1u) << use;
        EXPECT_EQ(recs[0].selData[1], expected) << use;
        recorded().clear();
    }
}

TEST_F(MonitorTest, WatchdogPreTimeoutInterruptMapsToHighNibble)
{
    service->setIpmiByte(0x00);
    const std::vector<std::pair<std::string, uint8_t>> cases = {
        {"None", 0x05}, {"SMI", 0x15},   {"NMI", 0x25},
        {"MI", 0x35},   {"Bogus", 0xFF},
    };
    for (const auto& [irq, expected] : cases)
    {
        std::string path = uniquePath("/test/watchdog/irq");
        service->setGetAll(path,
                           watchdogProps(wdtAction + "None", wdtInterrupt + irq,
                                         wdtUse + "OEM", 2000));
        emitWatchdog(path, wdtAction + "PowerCycle");
        auto recs = settle();
        ASSERT_EQ(recs.size(), 1u) << irq;
        EXPECT_EQ(recs[0].selData[1], expected) << irq;
        recorded().clear();
    }
}

TEST_F(MonitorTest, WatchdogMissingOptionalPropertiesUseDefaults)
{
    service->setIpmiByte(0x00);
    std::string path = uniquePath("/test/watchdog/empty");
    service->setGetAll(path, {});
    emitWatchdog(path, wdtAction + "HardReset");
    auto recs = settle();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].selData[1], 0xFF);
    EXPECT_EQ(recs[0].message,
              " enable watchdog countdown 0 seconds HardReset action");
}

TEST_F(MonitorTest, WatchdogNoLogBitSuppressesRecord)
{
    service->setIpmiByte(0x80);
    std::string path = uniquePath("/test/watchdog/nolog");
    service->setGetAll(path,
                       watchdogProps(wdtAction + "None", wdtInterrupt + "None",
                                     wdtUse + "SMSOS", 5000));
    emitWatchdog(path, wdtAction + "HardReset");
    EXPECT_TRUE(settle().empty());
    service->setIpmiByte(0x00);
}

TEST_F(MonitorTest, WatchdogDirectCallReadsExpireActionAndLogsDisable)
{
    service->setIpmiByte(0x00);
    std::string path = uniquePath("/test/watchdog/direct");
    service->setGetAll(
        path, watchdogProps(wdtAction + "PowerCycle", wdtInterrupt + "None",
                            wdtUse + "OSLoad", 60000));
    service->emitSignal(path, "xyz.test.Direct", "TestWdtDirectOn",
                        [](sd_bus_message*) {});
    service->emitSignal(path, "xyz.test.Direct", "TestWdtDirectOff",
                        [](sd_bus_message*) {});
    auto recs = settle();
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_TRUE(recs[0].assert);
    EXPECT_EQ(recs[0].selData[0], 0x03);
    EXPECT_EQ(recs[0].message,
              "OSLoad enable watchdog countdown 60 seconds PowerCycle "
              "action");
    EXPECT_FALSE(recs[1].assert);
    EXPECT_EQ(recs[1].message,
              "OSLoad disable watchdog countdown 60 seconds PowerCycle "
              "action");
}

TEST_F(MonitorTest, WatchdogStatusFailureSkipsLog)
{
    service->setIpmiByte(0x00);
    std::string path = uniquePath("/test/watchdog/fail");
    service->failGetAll(path);
    emitWatchdog(path, wdtAction + "HardReset");
    EXPECT_TRUE(settle().empty());
}

// ── pulse monitor ───────────────────────────────────────────────────────────

TEST_F(MonitorTest, PulseHostStateChangesProduceNoSelRecord)
{
    const std::string hostIface = "xyz.openbmc_project.State.Host";
    const std::string hostPath = "/xyz/openbmc_project/state/host0";
    emitPropsChanged(
        hostPath, hostIface,
        {{"CurrentHostState",
          Var::S("xyz.openbmc_project.State.Host.HostState.Off")}});
    emitPropsChanged(
        hostPath, hostIface,
        {{"CurrentHostState",
          Var::S("xyz.openbmc_project.State.Host.HostState.Running")}});
    emitPropsChanged(
        hostPath, hostIface,
        {{"CurrentHostState",
          Var::S("xyz.openbmc_project.State.Host.HostState.Quiesced")}});
    emitPropsChanged(
        "/some/other/path", hostIface,
        {{"CurrentHostState",
          Var::S("xyz.openbmc_project.State.Host.HostState.Off")}});
    emitPropsChanged(
        hostPath, hostIface,
        {{"RequestedHostTransition",
          Var::S("xyz.openbmc_project.State.Host.Transition.On")}});
    emitPropsChanged(hostPath, hostIface, {});
    EXPECT_TRUE(settle().empty());
}

// ── host error monitor ──────────────────────────────────────────────────────

const std::string thermTripIface =
    "xyz.openbmc_project.HostErrorMonitor.Processor.ThermalTrip";
const std::string ierrIface =
    "xyz.openbmc_project.HostErrorMonitor.Processor.IERR";

TEST_F(MonitorTest, HostErrorThermalTripAssertAndDeassert)
{
    std::string path =
        uniquePath("/xyz/openbmc_project/HostErrorMonitor/Processor/Trip");
    emitPropsChanged(path, thermTripIface, {{"Asserted", Var::B(true)}});
    emitPropsChanged(path, thermTripIface, {{"Asserted", Var::B(true)}});
    emitPropsChanged(path, thermTripIface, {{"Asserted", Var::B(false)}});
    emitPropsChanged(path, thermTripIface, {{"Asserted", Var::B(false)}});
    auto recs = settle();
    std::string name = path.substr(path.find_last_of('/') + 1);
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(recs[0].message, name + " Asserted");
    EXPECT_TRUE(recs[0].assert);
    EXPECT_EQ(recs[0].path, path);
    EXPECT_EQ(recs[0].selData, (std::vector<uint8_t>{0x01, 0xff, 0xff}));
    EXPECT_EQ(recs[0].genId, selBMCGenID);
    EXPECT_EQ(recs[1].message, name + " De-Asserted");
    EXPECT_FALSE(recs[1].assert);
}

TEST_F(MonitorTest, HostErrorIerrUsesZeroSelType)
{
    std::string path =
        uniquePath("/xyz/openbmc_project/HostErrorMonitor/Processor/Ierr");
    emitPropsChanged(path, ierrIface, {{"Asserted", Var::B(true)}});
    auto recs = settle();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].selData, (std::vector<uint8_t>{0x00, 0xff, 0xff}));
}

TEST_F(MonitorTest, HostErrorIgnoresMissingAssertedAndEmptyProperties)
{
    std::string path =
        uniquePath("/xyz/openbmc_project/HostErrorMonitor/Processor/Other");
    emitPropsChanged(path, ierrIface, {{"Unrelated", Var::B(true)}});
    emitPropsChanged(path, ierrIface, {});
    EXPECT_TRUE(settle().empty());
}

// ── threshold alarm monitor ─────────────────────────────────────────────────

struct AlarmCase
{
    const char* signal;
    const char* threshold;
    const char* direction;
    uint8_t offset;
    bool assert;
};

const AlarmCase alarmCases[] = {
    {"WarningLowAlarmAsserted", "warning low", "low", 0x00, true},
    {"WarningLowAlarmDeasserted", "warning low", "high", 0x00, false},
    {"WarningHighAlarmAsserted", "warning high", "high", 0x07, true},
    {"WarningHighAlarmDeasserted", "warning high", "low", 0x07, false},
    {"CriticalLowAlarmAsserted", "critical low", "low", 0x02, true},
    {"CriticalLowAlarmDeasserted", "critical low", "high", 0x02, false},
    {"CriticalHighAlarmAsserted", "critical high", "high", 0x09, true},
    {"CriticalHighAlarmDeasserted", "critical high", "low", 0x09, false},
};

TEST_F(MonitorTest, AlarmSignalsLogEncodedEventsForAllEightSignals)
{
    for (const auto& tc : alarmCases)
    {
        std::string path = uniquePath("/test/alarm/Sensor");
        std::string prop =
            std::string(tc.threshold).find("warning") == 0
                ? (std::string(tc.threshold).find("low") != std::string::npos
                       ? "WarningLow"
                       : "WarningHigh")
                : (std::string(tc.threshold).find("low") != std::string::npos
                       ? "CriticalLow"
                       : "CriticalHigh");
        configureSensor(path, 100, 0, {{prop, Var::D(40)}});
        service->emitSignal(
            path, "xyz.openbmc_project.Sensor.Threshold", tc.signal,
            [](sd_bus_message* m) { sd_bus_message_append(m, "d", 60.0); });
        auto recs = settle();
        ASSERT_EQ(recs.size(), 1u) << tc.signal;
        const auto& r = recs[0];
        EXPECT_EQ(r.path, path);
        EXPECT_EQ(r.assert, tc.assert) << tc.signal;
        EXPECT_EQ(r.selData[0],
                  tc.offset | thresholdEventDataTriggerReadingByte2 |
                      thresholdEventDataTriggerReadingByte3);
        EXPECT_EQ(r.selData[1], ipmi::getScaledIPMIValue(60.0, 100, 0));
        EXPECT_EQ(r.selData[2], ipmi::getScaledIPMIValue(40.0, 100, 0));
        EXPECT_EQ(r.message, path.substr(path.find_last_of('/') + 1) +
                                 " sensor crossed a " + tc.threshold +
                                 " threshold going " + tc.direction +
                                 ". Reading=" + std::to_string(60.0) +
                                 " Threshold=" + std::to_string(40.0) + ".");
        recorded().clear();
    }
}

TEST_F(MonitorTest, AlarmScaleAndRangeFailureHandling)
{
    std::string path = uniquePath("/test/alarm/Scaled");
    configureSensor(path, 0, 10, {{"WarningHigh", Var::X(500)}}, Var::X(-1));
    service->emitSignal(path, "xyz.openbmc_project.Sensor.Threshold",
                        "WarningHighAlarmAsserted", [](sd_bus_message* m) {
                            sd_bus_message_append(m, "d", 3.0);
                        });
    auto recs = settle();
    ASSERT_EQ(recs.size(), 1u);
    EXPECT_EQ(recs[0].selData[1], selEvtDataUnspecified);
    EXPECT_EQ(recs[0].selData[2], selEvtDataUnspecified);
    double scaled = 500.0 * std::pow(10, -1.0);
    EXPECT_NE(recs[0].message.find("Threshold=" + std::to_string(scaled)),
              std::string::npos);
}

TEST_F(MonitorTest, AlarmSensorValueFailureSkipsLog)
{
    std::string path = uniquePath("/test/alarm/NoGetAll");
    service->failGetAll(path);
    service->emitSignal(path, "xyz.openbmc_project.Sensor.Threshold",
                        "CriticalLowAlarmAsserted", [](sd_bus_message* m) {
                            sd_bus_message_append(m, "d", 3.0);
                        });
    EXPECT_TRUE(settle().empty());
}

TEST_F(MonitorTest, AlarmThresholdLookupFailureSkipsLog)
{
    std::string path = uniquePath("/test/alarm/NoGet");
    configureSensor(path, 100, 0, {});
    service->emitSignal(path, "xyz.openbmc_project.Sensor.Threshold",
                        "CriticalLowAlarmDeasserted", [](sd_bus_message* m) {
                            sd_bus_message_append(m, "d", 3.0);
                        });
    EXPECT_TRUE(settle().empty());
}

TEST_F(MonitorTest, AlarmMalformedSignalIsIgnored)
{
    std::string path = uniquePath("/test/alarm/Malformed");
    service->emitSignal(path, "xyz.openbmc_project.Sensor.Threshold",
                        "WarningLowAlarmAsserted", [](sd_bus_message* m) {
                            sd_bus_message_append(m, "s", "not-a-double");
                        });
    EXPECT_TRUE(settle().empty());
}

// ── crash monitor ───────────────────────────────────────────────────────────

TEST_F(MonitorTest, CrashFailedJobCreatesLogEntry)
{
    service->setCreateFail(false);
    size_t before = service->createCalls().size();
    emitJobRemoved("foo.service", "failed");
    settle();
    auto calls = service->createCalls();
    ASSERT_EQ(calls.size(), before + 1);
    EXPECT_EQ(calls.back().message,
              "Service foo.service has exited unsuccessfully");
    EXPECT_EQ(calls.back().level,
              "xyz.openbmc_project.Logging.Entry.Level.Error");
    EXPECT_EQ(calls.back().data.at("UNIT_NAME"), "foo.service");
}

TEST_F(MonitorTest, CrashSuccessfulJobIsIgnored)
{
    size_t before = service->createCalls().size();
    emitJobRemoved("bar.service", "done");
    settle();
    EXPECT_EQ(service->createCalls().size(), before);
}

TEST_F(MonitorTest, CrashLogCreationErrorIsTolerated)
{
    service->setCreateFail(true);
    size_t before = service->createCalls().size();
    emitJobRemoved("baz.service", "failed");
    settle();
    EXPECT_EQ(service->createCalls().size(), before + 1);
    service->setCreateFail(false);
}

TEST_F(MonitorTest, CrashMalformedSignalDoesNotCreateEntry)
{
    size_t before = service->createCalls().size();
    service->emitSignal(
        "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
        "JobRemoved",
        [](sd_bus_message* m) { sd_bus_message_append(m, "s", "bad"); });
    settle();
    EXPECT_EQ(service->createCalls().size(), before);
}

TEST_F(MonitorTest, HostErrorMalformedSignalIsIgnored)
{
    std::string path =
        uniquePath("/xyz/openbmc_project/HostErrorMonitor/Processor/Bad");
    service->emitSignal(path, "org.freedesktop.DBus.Properties",
                        "PropertiesChanged", [](sd_bus_message* m) {
                            sd_bus_message_append(
                                m, "s",
                                "xyz.openbmc_project.HostErrorMonitor."
                                "Processor.IERR");
                        });
    EXPECT_TRUE(settle().empty());
}

// ── doPefTask ───────────────────────────────────────────────────────────────

TEST_F(MonitorTest, DoPefTaskWithoutPathAndSensorTypeUsesDefaults)
{
    service->setPefFail(false);
    size_t before = service->pefCalls().size();
    doPefTask(conn, "", true, 7, {1, 2, 3}, 0x20, "hello", std::nullopt);
    auto calls = service->pefCalls();
    ASSERT_EQ(calls.size(), before + 1);
    const auto& c = calls.back();
    EXPECT_EQ(c.recordId, 7);
    EXPECT_EQ(c.sensorType, 0xff);
    EXPECT_EQ(c.sensorNum, 0xff);
    EXPECT_EQ(c.eventType, 0xff);
    EXPECT_EQ(c.d0, 1);
    EXPECT_EQ(c.d1, 2);
    EXPECT_EQ(c.d2, 3);
    EXPECT_EQ(c.genId, 0x20);
    EXPECT_EQ(c.message, "hello");
}

TEST_F(MonitorTest, DoPefTaskDeassertSetsDirectionBit)
{
    service->setPefFail(false);
    size_t before = service->pefCalls().size();
    doPefTask(conn, "", false, 1, {0, 0, 0}, 0x20, "x", uint8_t{0x01});
    auto calls = service->pefCalls();
    ASSERT_EQ(calls.size(), before + 1);
    EXPECT_EQ(calls.back().sensorType, 0x01);
    EXPECT_EQ(calls.back().sensorNum, 0xff);
    EXPECT_EQ(calls.back().eventType,
              static_cast<uint8_t>(getEventType(0x01) | 0x80));
}

TEST_F(MonitorTest, DoPefTaskAssertWithSensorTypeDerivesEventType)
{
    service->setPefFail(false);
    size_t before = service->pefCalls().size();
    doPefTask(conn, "", true, 2, {4, 5, 6}, 0x20, "y", uint8_t{0x02});
    auto calls = service->pefCalls();
    ASSERT_EQ(calls.size(), before + 1);
    EXPECT_EQ(calls.back().sensorType, 0x02);
    EXPECT_EQ(calls.back().eventType, getEventType(0x02));
}

TEST_F(MonitorTest, DoPefTaskToleratesServiceError)
{
    service->setPefFail(true);
    size_t before = service->pefCalls().size();
    EXPECT_NO_THROW(
        doPefTask(conn, "", true, 3, {0, 0, 0}, 0x20, "err", std::nullopt));
    EXPECT_EQ(service->pefCalls().size(), before + 1);
    service->setPefFail(false);
}

TEST_F(MonitorTest, DoPefTaskWithPathUsesProvidedValidSensorType)
{
    service->setPefFail(false);
    size_t before = service->pefCalls().size();
    doPefTask(conn, "/xyz/openbmc_project/sensors/temperature/NoSuch", true, 9,
              {1, 1, 1}, 0x20, "withpath", uint8_t{0x05});
    auto calls = service->pefCalls();
    ASSERT_EQ(calls.size(), before + 1);
    EXPECT_EQ(calls.back().recordId, 9);
    EXPECT_EQ(calls.back().sensorType, 0x05);
    EXPECT_EQ(calls.back().message, "withpath");
}

TEST_F(MonitorTest, DoPefTaskWithPathAndInvalidSensorTypeFallsBack)
{
    service->setPefFail(false);
    size_t before = service->pefCalls().size();
    doPefTask(conn, "/xyz/openbmc_project/sensors/temperature/NoSuch", false,
              10, {2, 2, 2}, 0x20, "badtype", uint8_t{0x00});
    auto calls = service->pefCalls();
    ASSERT_EQ(calls.size(), before + 1);
    EXPECT_EQ(calls.back().recordId, 10);
    EXPECT_NE(calls.back().sensorType, 0x00);
    EXPECT_EQ(calls.back().eventType & 0x80, 0x80);
}

TEST_F(MonitorTest, DoPefTaskWithPathAndNoSensorTypeDerivesFromPath)
{
    service->setPefFail(false);
    size_t before = service->pefCalls().size();
    doPefTask(conn, "/xyz/openbmc_project/sensors/temperature/NoSuch", true, 11,
              {3, 3, 3}, 0x20, "notype", std::nullopt);
    auto calls = service->pefCalls();
    ASSERT_EQ(calls.size(), before + 1);
    EXPECT_EQ(calls.back().recordId, 11);
    EXPECT_EQ(calls.back().message, "notype");
}

} // namespace
