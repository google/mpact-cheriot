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
#include "mpact/sim/generic/counters.h"
#include "mpact/sim/generic/data_buffer.h"
#include "mpact/sim/util/memory/tagged_flat_demand_memory.h"
#include "riscv/riscv_counter_csr.h"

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

// Writing the low half of a counter keeps the high half.
// Rule: on RV32, minstret/minstreth and mcycle/mcycleh are separate CSRs; a
// write to one half leaves the other unchanged (RISC-V privileged ISA, machine
// counters).
// Program: the counter is tied to its CSRs as in mpact_cheriot.cc and the high
// half set to 5; two instructions retire, then csrw <low>, x0 writes a value
// below the count, then csrr x1, <high>.
// Before (upstream): the low half's offset (0 - count) carried into the high
// half, so it read 4. Expected: the high half still reads 5.
class CounterHalvesTest : public CheriotStepTest {
 protected:
  void CheckLowWriteKeepsHigh(const std::string& low, const std::string& high,
                              ::mpact::sim::generic::SimpleCounter<uint64_t>*
                                  counter,
                              uint32_t csrw_low, uint32_t csrr_high) {
    using ::mpact::sim::riscv::RiscVCounterCsr;
    using ::mpact::sim::riscv::RiscVCounterCsrHigh;
    auto* low_csr = static_cast<RiscVCounterCsr<uint32_t, CheriotState>*>(
        state_->csr_set()->GetCsr(low).value());
    auto* high_csr = static_cast<RiscVCounterCsrHigh<CheriotState>*>(
        state_->csr_set()->GetCsr(high).value());
    low_csr->set_counter(counter);
    high_csr->set_counter(counter);
    high_csr->Set(5u);
    Put32(kCode, 0x0000'0013);      // addi x0, x0, 0
    Put32(kCode + 4, 0x0000'0013);  // addi x0, x0, 0
    Put32(kCode + 8, csrw_low);
    Put32(kCode + 12, csrr_high);
    Creg(1)->set_address(0xdeadbeef);
    Step(4);
    ExpectNoTrap(kCode + 16);
    EXPECT_EQ(Creg(1)->address(), 5u) << high;
  }
};

TEST_F(CounterHalvesTest, MinstretWriteKeepsMinstreth) {
  CheckLowWriteKeepsHigh("minstret", "minstreth",
                         top_->counter_num_instructions(),
                         0xb020'1073,   // csrw minstret, x0
                         0xb820'20f3);  // csrr x1, minstreth
}

TEST_F(CounterHalvesTest, McycleWriteKeepsMcycleh) {
  CheckLowWriteKeepsHigh("mcycle", "mcycleh", top_->counter_num_cycles(),
                         0xb000'1073,   // csrw mcycle, x0
                         0xb800'20f3);  // csrr x1, mcycleh
}

}  // namespace
