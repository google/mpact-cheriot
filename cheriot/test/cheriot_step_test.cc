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
using PB = CheriotRegister::PermissionBits;

constexpr uint32_t kCode = 0x1000;     // First instruction.
constexpr uint32_t kHandler = 0x2000;  // MTCC address (trap vector).

// mcause values.
constexpr uint32_t kNoTrap = 0;  // mcause after reset.
constexpr uint32_t kMachineTimerInterrupt = 0x8000'0007;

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

// Interrupts are taken only while mstatus.MIE = 1.
// Rule: "interrupts are globally enabled when xIE=1 and globally disabled when
// xIE=0." (RISC-V privileged ISA, mstatus). MPACT looks for interrupts after
// each instruction, so the decision must use MIE at that point.
// Program: MIE = 1, mie.MTIE = 1, mip.MTIP raised; at 0x1000
// csrrci x0, mstatus, 8 (0x30047073) clears MIE.
// Before (upstream): the interrupt seen while MIE was 1 was kept and taken
// after csrrci (mcause 0x80000007) although MIE was then 0.
// Expected: no interrupt; execution continues at 0x1004.
TEST_F(CheriotStepTest, NoInterruptAfterMieCleared) {
  state_->mstatus()->set_mie(1);
  state_->mstatus()->Submit();  // The setters are buffered.
  state_->mie()->set_mtie(1);
  state_->mip()->set_mtip(1);
  state_->CheckForInterrupt();
  ASSERT_TRUE(state_->is_interrupt_available());
  Put32(kCode, 0x3004'7073);  // csrrci x0, mstatus, 8
  Step();
  ExpectNoTrap(kCode + 4);
  EXPECT_EQ(state_->mstatus()->mie(), 0);
}

// Control for the test above: the same set-up with MIE left at 1 takes the
// interrupt after the instruction, on the fork and upstream.
// Program: at 0x1000 addi x0, x0, 0 (0x00000013).
// Expected: mcause 0x80000007, MEPCC 0x1004, PC at the trap vector.
TEST_F(CheriotStepTest, InterruptTakenWithMieSet) {
  state_->mstatus()->set_mie(1);
  state_->mstatus()->Submit();  // The setters are buffered.
  state_->mie()->set_mtie(1);
  state_->mip()->set_mtip(1);
  state_->CheckForInterrupt();
  ASSERT_TRUE(state_->is_interrupt_available());
  Put32(kCode, 0x0000'0013);  // nop
  Step();
  EXPECT_EQ(Csr("mcause"), kMachineTimerInterrupt);
  EXPECT_EQ(state_->mepcc()->address(), kCode + 4);
  EXPECT_EQ(Pc(), kHandler);
}

}  // namespace
