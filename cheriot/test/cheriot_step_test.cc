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

// Fetch outside PCC's bounds.
// Rule: "If PCC becomes untagged or the instruction is not entirely within the
// bounds of PCC, then an exception is raised." and "the value written to MEPCC
// when there is an instruction fetch bounds violation has its tag cleared."
// (CHERIoT ISA, instruction fetch; CHERIoT-Sail ext_fetch_check_pc and
// ext_handle_fetch_check_error). A jump may leave the bounds; the next fetch
// faults.
// Program: PCC bounds [0x1000, 0x1010); at 0x1000 jal x0, +0x20 (0x0200006f).
// The target is outside the bounds but representable, so PCC keeps its tag.
// Before (upstream): bounds violation, but MEPCC kept its tag.
// Expected: the jump retires; the fetch at 0x1020 raises a bounds violation
// on PCC (mcause 0x1c, mtval 0x401), MEPCC holds 0x1020 with its tag cleared.
TEST_F(CheriotStepTest, FetchOutOfBoundsIsBoundsViolation) {
  state_->pcc()->SetBounds(kCode, 0x10);
  state_->pcc()->set_address(kCode);
  Put32(kCode, 0x0200'006f);  // jal x0, +0x20
  Step();
  EXPECT_EQ(Csr("mcause"), kNoTrap);
  Step();
  ExpectTrap(kCheriException, CapMtval(kPccIndex, kBoundsViolation),
             kCode + 0x20);
  EXPECT_FALSE(state_->mepcc()->tag());
}

// As above, but the jump target is outside PCC's representable range
// [0x1000, 0x1200), which clears PCC's tag here. CHERIoT-Sail keeps PCC's tag
// across the jump, so its fetch check still reports bounds.
// Program: PCC bounds [0x1000, 0x1010); at 0x1000 jal x0, +0x400 (0x4000006f).
// Before (upstream): tag violation on PCC (mtval 0x402).
// Expected: bounds violation on PCC (mtval 0x401) at 0x1400, MEPCC untagged.
TEST_F(CheriotStepTest, FetchOutsideRepresentableRangeIsBoundsViolation) {
  state_->pcc()->SetBounds(kCode, 0x10);
  state_->pcc()->set_address(kCode);
  Put32(kCode, 0x4000'006f);  // jal x0, +0x400
  Step();
  EXPECT_EQ(Csr("mcause"), kNoTrap);
  Step();
  ExpectTrap(kCheriException, CapMtval(kPccIndex, kBoundsViolation),
             kCode + 0x400);
  EXPECT_FALSE(state_->mepcc()->tag());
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
