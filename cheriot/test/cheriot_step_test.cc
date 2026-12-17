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
#include "cheriot/cheriot_top.h"
#include "googlemock/include/gmock/gmock.h"
#include "mpact/sim/generic/data_buffer.h"
#include "mpact/sim/util/memory/tagged_flat_demand_memory.h"

namespace {

using ::mpact::sim::cheriot::CheriotDecoder;
using ::mpact::sim::cheriot::CheriotRegister;
using ::mpact::sim::cheriot::CheriotState;
using ::mpact::sim::cheriot::CheriotTop;
using ::mpact::sim::util::TaggedFlatDemandMemory;

constexpr uint32_t kCode = 0x1000;     // First instruction.
constexpr uint32_t kHandler = 0x2000;  // MTCC address (trap vector).

// mcause values.
constexpr uint32_t kNoTrap = 0;  // mcause after reset.
constexpr uint32_t kCheriException = 0x1c;

// CHERIoT capability exception codes (mtval[4:0]) and register indices
// (mtval[10:5]); PCC is the special register 0b1'00000.
constexpr uint32_t kBoundsViolation = 0x01;
constexpr uint32_t kTagViolation = 0x02;
constexpr uint32_t kPccIndex = 0b1'00000;

constexpr uint32_t CapMtval(uint32_t index, uint32_t code) {
  return (index << 5) | code;
}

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

  void ExpectBoundsFault(uint32_t address) {
    ExpectTrap(kCheriException, CapMtval(kPccIndex, kBoundsViolation), address);
    EXPECT_FALSE(state_->mepcc()->tag());
  }

  void InstallJumpAction() {
    state_->pcc()->SetBounds(kCode, 0x10);
    Put32(kCode, 0x0200'006f);  // jal x0, +0x20
    auto action =
        top_->SetActionPoint(kCode, [this](uint64_t, int) { ++action_count_; });
    CHECK_OK(action.status());
  }

  int action_count_ = 0;
  TaggedFlatDemandMemory* mem_;
  CheriotState* state_;
  CheriotDecoder* decoder_;
  CheriotTop* top_;
};

// CHERIoT-Sail ext_fetch_check_pc and ext_handle_fetch_check_error:
// the jump retires, then the fetch faults and saves an untagged MEPCC.
TEST_F(CheriotStepTest, FetchOutOfBoundsIsBoundsViolation) {
  state_->pcc()->SetBounds(kCode, 0x10);
  Put32(kCode, 0x0200'006f);  // jal x0, +0x20
  Step();
  ExpectNoTrap(kCode + 0x20);
  Step();
  ExpectBoundsFault(kCode + 0x20);
}

// The target is also outside PCC's representable range [0x1000, 0x1200).
TEST_F(CheriotStepTest, FetchOutsideRepresentableRangeIsBoundsViolation) {
  state_->pcc()->SetBounds(kCode, 0x10);
  Put32(kCode, 0x4000'006f);  // jal x0, +0x400
  Step();
  ExpectNoTrap(kCode + 0x400);
  Step();
  ExpectBoundsFault(kCode + 0x400);
}

TEST_F(CheriotStepTest, TakenBranchOutsideRepresentableRange) {
  state_->pcc()->SetBounds(kCode, 0x10);
  Put32(kCode, 0x4000'0063);  // beq x0, x0, +0x400
  Step();
  ExpectNoTrap(kCode + 0x400);
  Step();
  ExpectBoundsFault(kCode + 0x400);
}

TEST_F(CheriotStepTest, IndirectJumpOutsideRepresentableRange) {
  Creg(2)->ResetExecuteRoot();
  Creg(2)->SetBounds(kCode, 0x10);
  Creg(2)->set_address(kCode);
  Put32(kCode, 0x4001'0067);  // cjr c2, 0x400
  Step();
  ExpectNoTrap(kCode + 0x400);
  Step();
  ExpectBoundsFault(kCode + 0x400);
}

TEST_F(CheriotStepTest, StepOverActionPointOnJump) {
  InstallJumpAction();
  Step();
  EXPECT_EQ(action_count_, 1);
  ExpectNoTrap(kCode + 0x20);
  Step();
  ExpectBoundsFault(kCode + 0x20);
}

TEST_F(CheriotStepTest, RunThroughActionPointOnJump) {
  InstallJumpAction();
  Put32(kHandler, 0x0000'0013);  // nop
  CHECK_OK(top_->SetSwBreakpoint(kHandler));
  CHECK_OK(top_->Run());
  CHECK_OK(top_->Wait());
  EXPECT_EQ(action_count_, 1);
  ExpectBoundsFault(kCode + 0x20);
}

// Keep the interrupted jump target distinct from the trap vector. The model
// diagnoses a recursive trap if EPC is the handler address.
TEST_F(CheriotStepTest, InterruptOnJumpUsesHandlerBounds) {
  state_->pcc()->SetBounds(kCode, 0x10);
  Put32(kCode, 0x4000'006f);     // jal x0, +0x400
  Put32(kHandler, 0x0010'0093);  // addi x1, x0, 1
  Put32(kHandler + 4, 0x3020'0073);  // mret
  state_->mstatus()->set_mie(1);
  state_->mstatus()->Submit();
  state_->mie()->set_mtie(1);
  state_->mip()->set_mtip(1);
  state_->CheckForInterrupt();
  Step();
  ExpectTrap(/*machine timer interrupt=*/0x8000'0007, 0, kCode + 0x400);
  state_->mip()->set_mtip(0);
  Step();
  EXPECT_EQ(Creg(1)->address(), 1u);
  EXPECT_EQ(Pc(), kHandler + 4);
  Step();
  EXPECT_EQ(Pc(), kCode + 0x400);
  Step();
  ExpectTrap(kCheriException, CapMtval(kPccIndex, kTagViolation),
             kCode + 0x400);
}

TEST_F(CheriotStepTest, IllegalHalfwordFitsAtEnd) {
  state_->pcc()->SetBounds(kCode, 2);
  Put16(kCode, 0x2000);
  Step();
  EXPECT_EQ(Csr("mcause"), 2u);
  EXPECT_TRUE(state_->mepcc()->tag());
  EXPECT_EQ(state_->mepcc()->address(), kCode);
  EXPECT_EQ(Pc(), kHandler);
}

TEST_F(CheriotStepTest, IllegalWordStraddlesEnd) {
  state_->pcc()->SetBounds(kCode, 2);
  Put32(kCode, 0x0000'000b);
  Step();
  ExpectBoundsFault(kCode);
}

// The jump's effect on the fetch check ends at a reset. An untagged PCC at the
// same address after the reset is a tag violation.
// Program: as above, then a reset, then PCC untagged at 0x1400.
// Expected: tag violation on PCC (mtval 0x402).
TEST_F(CheriotStepTest, ResetEndsJumpFetchCheck) {
  state_->pcc()->SetBounds(kCode, 0x10);
  state_->pcc()->set_address(kCode);
  Put32(kCode, 0x4000'006f);  // jal x0, +0x400
  Step();
  state_->Reset();
  state_->mtcc()->set_address(kHandler);
  state_->pcc()->set_address(kCode + 0x400);
  state_->pcc()->set_tag(false);
  Step();
  ExpectTrap(kCheriException, CapMtval(kPccIndex, kTagViolation),
             kCode + 0x400);
}

}  // namespace
