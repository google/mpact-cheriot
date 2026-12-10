// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// End-to-end tests: each test places real instruction encodings in memory,
// runs them through the decoder and CheriotTop::Step, and checks what software
// can observe (mcause, mtval, MEPCC, PCC and the general registers). This
// exercises the decoder, the semantic functions and the trap path together.
//
// The expected values come from the CHERIoT ISA and CHERIoT-Sail, the RISC-V
// privileged specification, or the CHERIoT Ibex documentation, as stated in
// each test.

#include <cstdint>
#include <string>

#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "cheriot/cheriot_decoder.h"
#include "cheriot/cheriot_register.h"
#include "cheriot/cheriot_state.h"
#include "cheriot/cheriot_test_rig_decoder.h"
#include "cheriot/cheriot_top.h"
#include "googlemock/include/gmock/gmock.h"
#include "mpact/sim/generic/data_buffer.h"
#include "mpact/sim/util/memory/tagged_flat_demand_memory.h"

namespace {

using ::mpact::sim::cheriot::CheriotDecoder;
using ::mpact::sim::cheriot::CheriotRegister;
using ::mpact::sim::cheriot::CheriotState;
using ::mpact::sim::cheriot::CheriotTestRigDecoder;
using ::mpact::sim::cheriot::CheriotTop;
using ::mpact::sim::util::TaggedFlatDemandMemory;
using PB = CheriotRegister::PermissionBits;

constexpr uint32_t kCode = 0x1000;     // First instruction.
constexpr uint32_t kHandler = 0x2000;  // MTCC address (trap vector).
constexpr uint32_t kData = 0x3000;     // Data for loads.

// mcause values.
constexpr uint32_t kNoTrap = 0;  // mcause after reset.

class CheriotStepTest : public testing::Test {
 protected:
  CheriotStepTest() {
    mem_ = new TaggedFlatDemandMemory(8);
    state_ = new CheriotState("test", mem_);
    decoder_ = new CheriotDecoder(state_, mem_);
    top_ = new CheriotTop("test", state_, decoder_);
    // PCC and MTCC are execute roots (all permissions, full bounds).
    state_->pcc()->ResetExecuteRoot();
    state_->pcc()->set_address(kCode);
    state_->mtcc()->ResetExecuteRoot();
    state_->mtcc()->set_address(kHandler);
  }

  ~CheriotStepTest() override {
    delete top_;
    delete decoder_;
    delete state_;
    delete mem_;
  }

  void Put32(uint32_t address, uint32_t word) {
    auto* db = state_->db_factory()->Allocate<uint32_t>(1);
    db->Set<uint32_t>(0, word);
    mem_->Store(address, db);
    db->DecRef();
  }

  // A 16-bit instruction followed by c.nop, so the next fetch is defined.
  void Put16(uint32_t address, uint16_t half) {
    Put32(address, 0x0001'0000u | half);
  }

  void Put8(uint32_t address, uint8_t byte) {
    auto* db = state_->db_factory()->Allocate<uint8_t>(1);
    db->Set<uint8_t>(0, byte);
    mem_->Store(address, db);
    db->DecRef();
  }

  uint32_t Get16(uint32_t address) {
    auto* db = state_->db_factory()->Allocate<uint16_t>(1);
    mem_->Load(address, db, nullptr, nullptr);
    uint32_t half = db->Get<uint16_t>(0);
    db->DecRef();
    return half;
  }

  void Step(int n = 1) { CHECK_OK(top_->Step(n).status()); }

  uint32_t Csr(const std::string& name) {
    auto csr = state_->csr_set()->GetCsr(name);
    CHECK_OK(csr.status()) << name;
    return csr.value()->GetUint32();
  }

  CheriotRegister* Creg(int n) {
    return static_cast<CheriotRegister*>(
        state_->registers()->at(absl::StrCat("c", n)));
  }

  uint32_t Pc() { return state_->pcc()->address(); }

  // The instruction at `epc` trapped with `cause` and `mtval`, and execution
  // continues at the trap vector.
  void ExpectTrap(uint32_t cause, uint32_t mtval, uint32_t epc) {
    EXPECT_EQ(Csr("mcause"), cause);
    EXPECT_EQ(Csr("mtval"), mtval);
    EXPECT_EQ(state_->mepcc()->address(), epc);
    EXPECT_EQ(Pc(), kHandler);
  }

  // The instruction executed without a trap.
  void ExpectNoTrap(uint32_t next_pc) {
    EXPECT_EQ(Csr("mcause"), kNoTrap);
    EXPECT_EQ(Pc(), next_pc);
  }

  TaggedFlatDemandMemory* mem_;
  CheriotState* state_;
  CheriotDecoder* decoder_;
  CheriotTop* top_;
};

// Zcb instructions.
// Rule: Zcb adds c.lbu, c.lhu, c.lh, c.sb, c.sh, c.zext.b, c.sext.b, c.zext.h,
// c.sext.h, c.not and c.mul (RISC-V Zc extensions); CHERIoT Ibex implements
// them.
// Before (upstream): every Zcb encoding raised an illegal instruction.
// Expected: each instruction executes and writes the value below.
TEST_F(CheriotStepTest, ZcbZextB) {
  Creg(8)->set_address(0x1234'56f0);
  Put16(kCode, 0x9c61);  // c.zext.b x8
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Creg(8)->address(), 0xf0);
}

TEST_F(CheriotStepTest, ZcbNot) {
  Creg(8)->set_address(0x0000'ff00);
  Put16(kCode, 0x9c75);  // c.not x8
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Creg(8)->address(), 0xffff'00ff);
}

TEST_F(CheriotStepTest, ZcbMul) {
  Creg(8)->set_address(7);
  Creg(9)->set_address(6);
  Put16(kCode, 0x9c45);  // c.mul x8, x9
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Creg(8)->address(), 42);
}

// c.lbu loads through the capability in the base register (c8 = memory root).
TEST_F(CheriotStepTest, ZcbLbu) {
  Creg(8)->ResetMemoryRoot();
  Creg(8)->set_address(kData);
  Put8(kData + 1, 0xa5);
  Put16(kCode, 0x8044);  // c.lbu x9, 1(x8)
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Creg(9)->address(), 0xa5);
}

TEST_F(CheriotStepTest, ZcbSextB) {
  Creg(8)->set_address(0x1234'5680);
  Put16(kCode, 0x9c65);  // c.sext.b x8
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Creg(8)->address(), 0xffff'ff80);
}

TEST_F(CheriotStepTest, ZcbZextH) {
  Creg(8)->set_address(0x1234'8765);
  Put16(kCode, 0x9c69);  // c.zext.h x8
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Creg(8)->address(), 0x8765);
}

TEST_F(CheriotStepTest, ZcbSextH) {
  Creg(8)->set_address(0x1234'8765);
  Put16(kCode, 0x9c6d);  // c.sext.h x8
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Creg(8)->address(), 0xffff'8765);
}

TEST_F(CheriotStepTest, ZcbLhu) {
  Creg(8)->ResetMemoryRoot();
  Creg(8)->set_address(kData);
  Put8(kData + 2, 0x65);
  Put8(kData + 3, 0x87);
  Put16(kCode, 0x8424);  // c.lhu x9, 2(x8)
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Creg(9)->address(), 0x8765);
}

TEST_F(CheriotStepTest, ZcbLh) {
  Creg(8)->ResetMemoryRoot();
  Creg(8)->set_address(kData);
  Put8(kData + 2, 0x65);
  Put8(kData + 3, 0x87);
  Put16(kCode, 0x8464);  // c.lh x9, 2(x8)
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Creg(9)->address(), 0xffff'8765);
}

TEST_F(CheriotStepTest, ZcbSb) {
  Creg(8)->ResetMemoryRoot();
  Creg(8)->set_address(kData);
  Creg(9)->set_address(0x1234'56a5);
  Put32(kData, 0);
  Put16(kCode, 0x8864);  // c.sb x9, 3(x8)
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Get16(kData + 2), 0xa500);
}

TEST_F(CheriotStepTest, ZcbSh) {
  Creg(8)->ResetMemoryRoot();
  Creg(8)->set_address(kData);
  Creg(9)->set_address(0x1234'8765);
  Put32(kData, 0);
  Put16(kCode, 0x8c24);  // c.sh x9, 2(x8)
  Step();
  ExpectNoTrap(kCode + 2);
  EXPECT_EQ(Get16(kData + 2), 0x8765);
  EXPECT_EQ(Get16(kData), 0);
}

// The TestRIG trace reports the registers each Zcb instruction reads and
// writes (rvfi_rd_addr, rvfi_rs1_addr, rvfi_rs2_addr).
TEST_F(CheriotStepTest, ZcbRegistersInTestRig) {
  CheriotTestRigDecoder rig_decoder(state_);
  struct Case {
    uint32_t word;
    int rd, rs1, rs2;
  };
  for (const Case& c : {Case{0x8044, 9, 8, 0},    // c.lbu x9, 1(x8)
                        Case{0x8464, 9, 8, 0},    // c.lh x9, 2(x8)
                        Case{0x8864, 0, 8, 9},    // c.sb x9, 3(x8)
                        Case{0x8c24, 0, 8, 9},    // c.sh x9, 2(x8)
                        Case{0x9c6d, 8, 8, 0},    // c.sext.h x8
                        Case{0x9c45, 8, 8, 9}}) {  // c.mul x8, x9
    CheriotTestRigDecoder::DecodeInfo info;
    auto* inst = rig_decoder.DecodeInstruction(kCode, c.word, info);
    inst->DecRef();
    EXPECT_EQ(info.rd, c.rd) << std::hex << c.word;
    EXPECT_EQ(info.rs1, c.rs1) << std::hex << c.word;
    EXPECT_EQ(info.rs2, c.rs2) << std::hex << c.word;
  }
}

}  // namespace
