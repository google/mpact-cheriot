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
#include "cheriot/cheriot_rvv_decoder.h"
#include "cheriot/cheriot_rvv_fp_decoder.h"
#include "cheriot/cheriot_state.h"
#include "cheriot/cheriot_test_rig_decoder.h"
#include "cheriot/cheriot_top.h"
#include "googlemock/include/gmock/gmock.h"
#include "mpact/sim/generic/data_buffer.h"
#include "mpact/sim/util/memory/tagged_flat_demand_memory.h"
#include "riscv/riscv_state.h"

namespace {

using ::mpact::sim::cheriot::CheriotDecoder;
using ::mpact::sim::cheriot::CheriotRegister;
using ::mpact::sim::cheriot::CheriotRVVDecoder;
using ::mpact::sim::cheriot::CheriotRVVFPDecoder;
using ::mpact::sim::cheriot::CheriotState;
using ::mpact::sim::cheriot::CheriotTestRigDecoder;
using ::mpact::sim::cheriot::CheriotTop;
using ::mpact::sim::util::TaggedFlatDemandMemory;
using PB = CheriotRegister::PermissionBits;

constexpr uint32_t kCode = 0x1000;     // First instruction.
constexpr uint32_t kHandler = 0x2000;  // MTCC address (trap vector).

// mcause values.
constexpr uint32_t kNoTrap = 0;  // mcause after reset.
constexpr uint32_t kIllegalInstruction = 2;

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

  // The instruction at `epc` raised an illegal instruction exception (mtval not
  // checked) and execution continues at the trap vector.
  void ExpectIllegal(uint32_t epc) {
    EXPECT_EQ(Csr("mcause"), kIllegalInstruction);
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

// Registers x16 to x31 do not exist.
// Rule: "CHERIoT mode implies RV32E and uses only 16 registers (x0-x15)."
// (CHERIoT Ibex documentation); in RV32E, x16-x31 are reserved (RISC-V
// unprivileged ISA, RV32E).
// Program: add x16, x0, x0 (0x00000833); then c.li x16, 1 (0x4805).
// Before (upstream): both executed and wrote x16.
// Expected: illegal instruction (mcause 2), x16 not written.
TEST_F(CheriotStepTest, X16IsIllegal) {
  Creg(16)->set_address(0x1234);
  Put32(kCode, 0x0000'0833);  // add x16, x0, x0
  Step();
  ExpectIllegal(kCode);
  EXPECT_EQ(Creg(16)->address(), 0x1234);
}

TEST_F(CheriotStepTest, CompressedX16IsIllegal) {
  Creg(16)->set_address(0x1234);
  Put16(kCode, 0x4805);  // c.li x16, 1
  Step();
  ExpectIllegal(kCode);
  EXPECT_EQ(Creg(16)->address(), 0x1234);
}

// A hint naming x16: c.addi x16, 0 (0x0801) decodes as a hint without
// operands. Expected: illegal instruction.
TEST_F(CheriotStepTest, CompressedHintX16IsIllegal) {
  Put16(kCode, 0x0801);  // c.addi x16, 0 (hint)
  Step();
  ExpectIllegal(kCode);
}

// The TestRIG decoder applies the same rule: add x16, x0, x0 and c.li x16, 1.
TEST_F(CheriotStepTest, X16IsIllegalInTestRig) {
  CheriotTestRigDecoder rig_decoder(state_);
  for (uint32_t word : {0x0000'0833u, 0x4805u}) {
    state_->csr_set()->GetCsr("mcause").value()->Set(0u);
    Creg(16)->set_address(0x1234);
    CheriotTestRigDecoder::DecodeInfo info;
    auto* inst = rig_decoder.DecodeInstruction(kCode, word, info);
    inst->Execute(nullptr);
    inst->DecRef();
    EXPECT_EQ(Csr("mcause"), kIllegalInstruction) << std::hex << word;
    EXPECT_EQ(Creg(16)->address(), 0x1234u) << std::hex << word;
  }
}

// misa reports the register profile: base E (bit 4) by default, base I
// (bit 8) with RV32E off, and a reset keeps the profile.
TEST_F(CheriotStepTest, MisaFollowsRegisterProfile) {
  EXPECT_EQ(Csr("misa") & 0x110, 0x010u);
  state_->set_rv32e(false);
  EXPECT_EQ(Csr("misa") & 0x110, 0x100u);
  state_->Reset();
  EXPECT_EQ(Csr("misa") & 0x110, 0x100u);
  state_->set_rv32e(true);
  EXPECT_EQ(Csr("misa") & 0x110, 0x010u);
}

// The rule follows the register profile: with RV32E off, add x16, x0, x0
// executes.
TEST_F(CheriotStepTest, X16ExecutesWithoutRv32e) {
  state_->set_rv32e(false);
  Creg(16)->set_address(0x1234);
  Put32(kCode, 0x0000'0833);  // add x16, x0, x0
  Step();
  ExpectNoTrap(kCode + 4);
  EXPECT_EQ(Creg(16)->address(), 0u);
}

// A profile change applies to instructions already decoded: add x16, x0, x0
// executes with RV32E off, and the same instruction is illegal after RV32E is
// turned back on.
TEST_F(CheriotStepTest, X16FollowsProfileChange) {
  state_->set_rv32e(false);
  Put32(kCode, 0x0000'0833);  // add x16, x0, x0
  Step();
  ExpectNoTrap(kCode + 4);
  state_->set_rv32e(true);
  state_->pcc()->set_address(kCode);
  Creg(16)->set_address(0x1234);
  Step();
  ExpectIllegal(kCode);
  EXPECT_EQ(Creg(16)->address(), 0x1234u);
}

// The guest sees MXL in bits 31:30. The model uses bits 63:62 internally.
TEST_F(CheriotStepTest, MisaKeepsMxlAcrossProfileAndReset) {
  auto check_rv32 = [this](const char* stage) {
    SCOPED_TRACE(stage);
    EXPECT_EQ(Csr("misa") >> 30, 1u);
    EXPECT_EQ(state_->misa()->Xlen(), mpact::sim::riscv::RiscVXlen::RV32);
  };
  check_rv32("initial");
  state_->set_rv32e(false);
  check_rv32("RV32I");
  Put32(kCode, 0x3010'20f3);  // csrr x1, misa
  Step();
  ExpectNoTrap(kCode + 4);
  EXPECT_EQ(Creg(1)->address() >> 30, 1u);
  state_->set_rv32e(true);
  check_rv32("RV32E");
  state_->Reset();
  check_rv32("reset");
}

// Step-over and the opcode counters use the decoder's result before execution.
TEST_F(CheriotStepTest, CallAboveX15DecodesAsIllegal) {
  constexpr uint32_t kCall = 0x0040'086f;  // jal x16, +4
  Put32(kCode, kCall);
  auto check_illegal = [](auto* inst, auto none) {
    EXPECT_EQ(inst->opcode(), static_cast<int>(none)) << inst->AsString();
    EXPECT_EQ(inst->AsString(), "Illegal instruction at 0x00001000");
    inst->DecRef();
  };
  CheriotRVVDecoder rvv(state_, mem_);
  CheriotRVVFPDecoder rvv_fp(state_, mem_);
  CheriotTestRigDecoder rig(state_);
  CheriotTestRigDecoder::DecodeInfo info;
  check_illegal(decoder_->DecodeInstruction(kCode),
                CheriotDecoder::OpcodeEnum::kNone);
  check_illegal(rvv.DecodeInstruction(kCode),
                CheriotRVVDecoder::OpcodeEnum::kNone);
  check_illegal(rvv_fp.DecodeInstruction(kCode),
                CheriotRVVFPDecoder::OpcodeEnum::kNone);
  check_illegal(rig.DecodeInstruction(kCode, kCall, info),
                CheriotTestRigDecoder::OpcodeEnum::kNone);
  // Step-over asks CheriotTop for this same instruction.
  auto inst = top_->GetInstruction(kCode);
  ASSERT_TRUE(inst.ok());
  check_illegal(*inst, CheriotDecoder::OpcodeEnum::kNone);
  Step();
  ExpectIllegal(kCode);
  auto counter = [this](CheriotDecoder::OpcodeEnum op) {
    return top_->GetCounter(
        absl::StrCat("num_", decoder_->GetOpcodeName(static_cast<int>(op))));
  };
  auto* calls = counter(CheriotDecoder::OpcodeEnum::kCheriotJal);
  ASSERT_NE(calls, nullptr);
  EXPECT_EQ(calls->ToString(), "0");
  auto* illegal = counter(CheriotDecoder::OpcodeEnum::kNone);
  ASSERT_NE(illegal, nullptr);
  EXPECT_EQ(illegal->ToString(), "1");

  // The same encoding is a valid call with the full register file.
  state_->set_rv32e(false);
  auto* call = decoder_->DecodeInstruction(kCode);
  EXPECT_EQ(call->opcode(),
            static_cast<int>(CheriotDecoder::OpcodeEnum::kCheriotJal));
  call->DecRef();
}

}  // namespace
