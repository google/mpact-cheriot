#include <dlfcn.h>

#include <cstdint>
#include <string>

#include "absl/debugging/leak_check.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "googlemock/include/gmock/gmock.h"

namespace {

constexpr char kFileName[] = "librenode_mpact_cheriot.so";

constexpr char kDepotPath[] = "cheriot/";

class LibRenodeMpactCheriotSoTest : public ::testing::Test {
 protected:
  LibRenodeMpactCheriotSoTest() {
    std::string path = absl::StrCat(kDepotPath, kFileName);
    absl::LeakCheckDisabler disabler;  // Ignore leaks from dlopen.
    lib_ = dlopen(path.c_str(), RTLD_LAZY);
    CHECK_NE(lib_, nullptr);
  }

  ~LibRenodeMpactCheriotSoTest() { dlclose(lib_); }

  // Look up a function in the library.
  template <typename Function>
  Function* Lookup(const char* name) {
    return reinterpret_cast<Function*>(dlsym(lib_, name));
  }

  void* lib_ = nullptr;
};

TEST_F(LibRenodeMpactCheriotSoTest, Construct) {
  EXPECT_NE(dlsym(lib_, "construct"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, ConstructWithSysbus) {
  EXPECT_NE(dlsym(lib_, "construct_with_sysbus"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, Connect) {
  EXPECT_NE(dlsym(lib_, "connect"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, ConnectWithSysbus) {
  EXPECT_NE(dlsym(lib_, "connect_with_sysbus"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, Destruct) {
  EXPECT_NE(dlsym(lib_, "destruct"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, GetRegInfoSize) {
  EXPECT_NE(dlsym(lib_, "get_reg_info_size"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, GetRegInfo) {
  EXPECT_NE(dlsym(lib_, "get_reg_info"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, LoadElf) {
  EXPECT_NE(dlsym(lib_, "load_elf"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, ReadRegister) {
  EXPECT_NE(dlsym(lib_, "read_register"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, WriteRegister) {
  EXPECT_NE(dlsym(lib_, "write_register"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, ReadMemory) {
  EXPECT_NE(dlsym(lib_, "read_memory"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, WriteMemory) {
  EXPECT_NE(dlsym(lib_, "write_memory"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, Reset) {
  EXPECT_NE(dlsym(lib_, "reset"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, Step) {
  EXPECT_NE(dlsym(lib_, "step"), nullptr);
}

TEST_F(LibRenodeMpactCheriotSoTest, SetConfig) {
  EXPECT_NE(dlsym(lib_, "set_config"), nullptr);
}

// Check that loading a capability uses the bits at revocationMemoryBase.
TEST_F(LibRenodeMpactCheriotSoTest, RevocationMemory) {
  constexpr uint32_t kPc = 0x7b1;
  constexpr uint32_t kA2 = 0x100c;
  // Store the memory root and load it back. Its base is 0, so it's revoked by
  // the first bit.
  constexpr uint32_t kCode[] = {
      0x03d0055b,  // cspecialr ca0, mtdc
      0x10a53023,  // csc ca0, 0x100(ca0)
      0x10053583,  // clc ca1, 0x100(ca0)
      0xfe45865b,  // cgettag a2, ca1
  };
  char cpu_type[] = "Mpact.Cheriot";
  const char* names[] = {"memoryBase", "memorySize", "revocationMemoryBase"};
  const char* values[] = {"0x0", "0x1000", "0x800"};

  auto write_memory =
      Lookup<uint64_t(int32_t, uint64_t, const char*, uint64_t)>(
          "write_memory");
  int32_t id = Lookup<int32_t(char*, int32_t)>("construct")(cpu_type, 16);
  ASSERT_EQ(Lookup<int32_t(int32_t, const char*[], const char*[], int32_t)>(
                "set_config")(id, names, values, 3),
            0);
  write_memory(id, 0, reinterpret_cast<const char*>(kCode), sizeof(kCode));
  for (char revoked : {0, 1}) {
    write_memory(id, 0x800, &revoked, 1);
    Lookup<int32_t(int32_t, uint32_t, uint64_t)>("write_register")(id, kPc, 0);
    int32_t status;
    EXPECT_EQ(
        Lookup<uint64_t(int32_t, uint64_t, int32_t*)>("step")(id, 4, &status),
        4);
    uint64_t tag;
    Lookup<int32_t(int32_t, uint32_t, uint64_t*)>("read_register")(id, kA2,
                                                                   &tag);
    EXPECT_EQ(tag, !revoked);
  }
  Lookup<void(int32_t)>("destruct")(id);
}

TEST_F(LibRenodeMpactCheriotSoTest, SetIrqValue) {
  EXPECT_NE(dlsym(lib_, "set_irq_value"), nullptr);
}

}  // namespace
