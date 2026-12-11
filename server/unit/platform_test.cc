#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#endif

// The CPU model hardcharger_server_info() and the instances row report on Linux, from
// /proc/cpuinfo's text: x86's "model name", a board's "Model", and ARM's implementer and
// part ids, which is all most ARM kernels give (AWS Graviton, Azure Cobalt).
#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>

#include "platform.hpp"

#ifndef _WIN32
#include <sys/resource.h>
#endif

using hardcharger::CpuModelFromCpuinfo;

TEST(ClientIpAddress, StripsOnlyEndpointPortsAndNormalizesMappedIpv6) {
  EXPECT_EQ(hardcharger::ClientIpAddress("127.0.0.1:43122"), "127.0.0.1");
  EXPECT_EQ(hardcharger::ClientIpAddress("192.0.2.20"), "192.0.2.20");
  EXPECT_EQ(hardcharger::ClientIpAddress("[::1]:43122"), "::1");
  EXPECT_EQ(hardcharger::ClientIpAddress("[2001:db8::20]"), "2001:db8::20");
  EXPECT_EQ(hardcharger::ClientIpAddress("[::ffff:127.0.0.1]:43122"), "127.0.0.1");
  EXPECT_EQ(hardcharger::ClientIpAddress("::1"), "::1");
  EXPECT_TRUE(hardcharger::ClientIpAddress("").empty());
  EXPECT_TRUE(hardcharger::ClientIpAddress("not-an-ip").empty());
}

TEST(LocalIpAddresses, IncludesAnActiveLoopbackInterface) {
  const auto addresses = hardcharger::LocalIpAddresses();
  bool found = false;
  for (const auto& text : addresses) {
    boost::system::error_code ec;
    const auto address = boost::asio::ip::make_address(text, ec);
    if (!ec && address.is_loopback()) found = true;
  }
  EXPECT_TRUE(found);
}

TEST(CpuModelFromCpuinfo, X86ModelName) {
  EXPECT_EQ(CpuModelFromCpuinfo("processor\t: 0\nvendor_id\t: AuthenticAMD\nmodel\t\t: 17\n"
                                "model name\t: AMD EPYC 9R14 96-Core Processor\nflags\t\t: fpu\n"),
            "AMD EPYC 9R14 96-Core Processor");
}

TEST(CpuModelFromCpuinfo, ModelLineOfABoard) {
  EXPECT_EQ(CpuModelFromCpuinfo("processor\t: 0\nCPU implementer\t: 0x41\nCPU part\t: 0xd08\n\n"
                                "Hardware\t: BCM2835\nModel\t\t: Raspberry Pi 4 Model B Rev 1.4\n"),
            "Raspberry Pi 4 Model B Rev 1.4");
}

TEST(CpuModelFromCpuinfo, ArmImplementerAndPart) {
  const std::string graviton3 =
      "processor\t: 0\nBogoMIPS\t: 2100.00\nFeatures\t: fp asimd evtstrm\nCPU implementer\t: 0x41\n"
      "CPU architecture: 8\nCPU variant\t: 0x1\nCPU part\t: 0xd40\nCPU revision\t: 1\n\n"
      "processor\t: 1\nCPU implementer\t: 0x41\nCPU part\t: 0xd40\n";
  EXPECT_EQ(CpuModelFromCpuinfo(graviton3), "ARM Neoverse-V1");
  EXPECT_EQ(CpuModelFromCpuinfo("CPU implementer\t: 0x41\r\nCPU part\t: 0xd49\r\n"), "ARM Neoverse-N2");
  EXPECT_EQ(CpuModelFromCpuinfo("CPU implementer\t: 0xc0\nCPU part\t: 0xac3\n"), "Ampere AmpereOne");
}

TEST(CpuModelFromCpuinfo, UnknownArmPartKeepsTheIds) {
  EXPECT_EQ(CpuModelFromCpuinfo("CPU implementer\t: 0x41\nCPU part\t: 0xd99\n"), "ARM implementer 0x41 part 0xd99");
  EXPECT_EQ(CpuModelFromCpuinfo("CPU implementer\t: 0x51\nCPU part\t: 0x001\n"),
            "Qualcomm implementer 0x51 part 0x001");
}

TEST(CpuModelFromCpuinfo, NothingToGo) {
  EXPECT_EQ(CpuModelFromCpuinfo(""), "");
  EXPECT_EQ(CpuModelFromCpuinfo("processor\t: 0\nBogoMIPS\t: 50.00\n"), "");
  // A key that only starts like one ("Model name"-like prefixes) isn't taken.
  EXPECT_EQ(CpuModelFromCpuinfo("Modelx\t: no\nmodel\t\t: 17\n"), "");
  EXPECT_EQ(CpuModelFromCpuinfo("CPU implementer\t: 0x41\n"), "");
}

// The container limits behind hardcharger_cgroup_memory_limit_bytes and
// hardcharger_cgroup_cpu_quota_cores, read from a scratch cgroup file system.
namespace {

class CGroupDirectory {
 public:
  CGroupDirectory()
      : root_(std::filesystem::temp_directory_path() /
              ("hardcharger-cgroup-test-" + std::to_string(hardcharger::ProcessId()) + "-" +
               ::testing::UnitTest::GetInstance()->current_test_info()->name())) {
    std::filesystem::remove_all(root_);
    std::filesystem::create_directories(root_);
  }
  ~CGroupDirectory() {
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
  }
  void Write(const std::string& relative, const std::string& text) const {
    const auto path = root_ / relative;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << text;
  }
  std::string root() const { return hardcharger::Utf8Path(root_); }

 private:
  std::filesystem::path root_;
};

}  // namespace

using hardcharger::ReadCGroupLimits;

TEST(CGroupLimits, Version2Limits) {
  CGroupDirectory dir;
  dir.Write("memory.max", "2147483648\n");
  dir.Write("cpu.max", "150000 100000\n");
  const auto limits = ReadCGroupLimits(dir.root());
  EXPECT_EQ(limits.memory_limit_bytes, 2147483648.0);
  EXPECT_DOUBLE_EQ(limits.cpu_quota_cores, 1.5);
}

TEST(CGroupLimits, Version2WithoutLimits) {
  CGroupDirectory dir;
  dir.Write("memory.max", "max\n");
  dir.Write("cpu.max", "max 100000\n");
  // v1 files beside them are not read: memory.max exists, so this is cgroup v2.
  dir.Write("memory/memory.limit_in_bytes", "1073741824\n");
  const auto limits = ReadCGroupLimits(dir.root());
  EXPECT_TRUE(std::isnan(limits.memory_limit_bytes));
  EXPECT_TRUE(std::isnan(limits.cpu_quota_cores));
}

TEST(CGroupLimits, Version1Limits) {
  CGroupDirectory dir;
  dir.Write("memory/memory.limit_in_bytes", "536870912\n");
  dir.Write("cpu/cpu.cfs_quota_us", "50000\n");
  dir.Write("cpu/cpu.cfs_period_us", "100000\n");
  const auto limits = ReadCGroupLimits(dir.root());
  EXPECT_EQ(limits.memory_limit_bytes, 536870912.0);
  EXPECT_DOUBLE_EQ(limits.cpu_quota_cores, 0.5);
}

TEST(CGroupLimits, Version1WithoutLimits) {
  CGroupDirectory dir;
  // "No limit" in v1 is PAGE_COUNTER_MAX rounded to the page size, and a quota of -1.
  dir.Write("memory/memory.limit_in_bytes", "9223372036854771712\n");
  dir.Write("cpu/cpu.cfs_quota_us", "-1\n");
  dir.Write("cpu/cpu.cfs_period_us", "100000\n");
  const auto limits = ReadCGroupLimits(dir.root());
  EXPECT_TRUE(std::isnan(limits.memory_limit_bytes));
  EXPECT_TRUE(std::isnan(limits.cpu_quota_cores));
}

TEST(CGroupLimits, NoCGroupFileSystemOrGarbage) {
  CGroupDirectory dir;
  auto limits = ReadCGroupLimits(dir.root() + "/missing");
  EXPECT_TRUE(std::isnan(limits.memory_limit_bytes));
  EXPECT_TRUE(std::isnan(limits.cpu_quota_cores));
  dir.Write("memory.max", "lots\n");
  dir.Write("cpu.max", "100000\n");  // no period
  limits = ReadCGroupLimits(dir.root());
  EXPECT_TRUE(std::isnan(limits.memory_limit_bytes));
  EXPECT_TRUE(std::isnan(limits.cpu_quota_cores));
}

// The process_* readings are known on Linux, macOS and Windows (open descriptors aside
// on Windows, which has handles instead).
TEST(ProcessStats, AreKnownAndSane) {
  const double now = static_cast<double>(std::time(nullptr));
  const double started = hardcharger::ProcessStartTimeSeconds();
  EXPECT_LE(started, now + 1);
  EXPECT_GT(started, now - 3600);
  EXPECT_GE(hardcharger::ProcessThreads(), 1);
#ifndef _WIN32
  EXPECT_GE(hardcharger::ProcessOpenFds(), 3);  // stdin, stdout, stderr at least
#endif
}

// Issue #8: a process started at a low soft limit (Docker's and systemd's 1024) is raised
// to the hard limit; one already there is left alone.
#ifdef _WIN32
TEST(RaiseOpenFileLimit, IsNotApplicableOnWindows) { EXPECT_FALSE(hardcharger::RaiseOpenFileLimit()); }
#else
TEST(RaiseOpenFileLimit, RaisesALowSoftLimitToTheHardLimit) {
  rlimit original{};
  ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &original), 0);
  ASSERT_TRUE(original.rlim_max == RLIM_INFINITY || original.rlim_max > 256) << original.rlim_max;
  rlimit low = original;
  low.rlim_cur = 256;
  ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &low), 0);

  const auto raised = hardcharger::RaiseOpenFileLimit();
  rlimit now{};
  ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &now), 0);
  ASSERT_TRUE(raised);
  EXPECT_EQ(raised->before, 256u);
  EXPECT_GT(raised->after, 256u);
  EXPECT_EQ(static_cast<uint64_t>(now.rlim_cur), raised->after);
  EXPECT_LE(raised->after, raised->hard);

  const auto again = hardcharger::RaiseOpenFileLimit();
  ASSERT_TRUE(again);
  EXPECT_EQ(again->before, raised->after);
  EXPECT_EQ(again->after, raised->after);
  setrlimit(RLIMIT_NOFILE, &original);
}
#endif

TEST(PrivateDirectory, CustomParentIsPreservedAndChildrenAreIsolated) {
  const auto parent = hardcharger::MakePrivateTempDirectory("hc-private-test-");
  const auto first = hardcharger::MakePrivateTempDirectory("child-", parent);
  const auto second = hardcharger::MakePrivateTempDirectory("child-", parent);
  EXPECT_NE(first, second);
  EXPECT_EQ(hardcharger::PathFromUtf8(first).parent_path(), hardcharger::PathFromUtf8(parent));
  EXPECT_TRUE(hardcharger::IsWritableDirectory(first));
#ifndef _WIN32
  EXPECT_EQ(std::filesystem::status(hardcharger::PathFromUtf8(first)).permissions() & std::filesystem::perms::all,
            std::filesystem::perms::owner_all);
#else
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  PACL dacl = nullptr;
  ASSERT_EQ(GetNamedSecurityInfoW(hardcharger::PathFromUtf8(first).c_str(), SE_FILE_OBJECT,
                                 DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &descriptor), ERROR_SUCCESS);
  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  EXPECT_TRUE(GetSecurityDescriptorControl(descriptor, &control, &revision));
  EXPECT_TRUE(control & SE_DACL_PROTECTED);
  ASSERT_NE(dacl, nullptr);
  EXPECT_EQ(dacl->AceCount, 1);
  void* ace = nullptr;
  ASSERT_TRUE(GetAce(dacl, 0, &ace));
  const auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
  EXPECT_EQ(allowed->Header.AceType, ACCESS_ALLOWED_ACE_TYPE);
  EXPECT_EQ(allowed->Header.AceFlags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE),
            OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE);
  EXPECT_EQ(allowed->Mask, FILE_ALL_ACCESS);
  LocalFree(descriptor);
#endif
  std::filesystem::remove_all(hardcharger::PathFromUtf8(first));
  EXPECT_TRUE(std::filesystem::is_directory(hardcharger::PathFromUtf8(parent)));
  EXPECT_TRUE(std::filesystem::is_directory(hardcharger::PathFromUtf8(second)));
  std::filesystem::remove_all(hardcharger::PathFromUtf8(parent));
}

// The init SQL runs on a thread with the statement threads' stack (engine.cc): the main
// thread has 1 MB on Windows, an embedding's thread 512 KB on macOS and iOS.
namespace {
#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
int UseStack(int frames) {
  volatile char block[64 * 1024];
  for (std::size_t i = 0; i < sizeof(block); i += 4096) block[i] = static_cast<char>(frames);
  if (frames == 0) return block[0];
  return UseStack(frames - 1) + block[4096];  // (not a tail call: the frame stays)
}
}  // namespace

TEST(RunWithStack, RunsTheBodyOnAThreadWithTheStackAskedFor) {
  std::size_t bytes = 0;
  int used = -1;
  hardcharger::RunWithStack(hardcharger::kStatementThreadStackBytes, [&] {
    bytes = hardcharger::CurrentThreadStackBytes();
    used = UseStack(96);  // 6 MB: a 512 KB or 1 MB stack stops the test process here
  });
  EXPECT_GE(bytes, hardcharger::kStatementThreadStackBytes);
  EXPECT_NE(used, -1);  // the body ran to its end
  // What the body throws is rethrown to the caller.
  EXPECT_THROW(hardcharger::RunWithStack(hardcharger::kStatementThreadStackBytes,
                                         [] { throw std::invalid_argument("init SQL failed"); }),
               std::invalid_argument);
}
