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
constexpr uint32_t kData = 0x3000;     // Data for loads.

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

// A CSR that does not exist.
// Rule: "Attempts to access a non-existent CSR raise an illegal instruction
// exception." (RISC-V privileged ISA, CSR address mapping).
// Program: csrr x1, 0x30b (0x30b020f3), a machine-level CSR number that neither
// the privileged specification nor Ibex defines. (An S-mode number such as satp
// is rejected by the privilege check on both versions, so it does not show
// this.) Before (upstream): an error was logged and execution continued at
// 0x1004. Expected: illegal instruction (mcause 2), x1 not written.
TEST_F(CheriotStepTest, MissingCsrIsIllegal) {
  Creg(1)->set_address(0xdead'beef);
  Put32(kCode, 0x30b0'20f3);  // csrr x1, 0x30b
  Step();
  ExpectIllegal(kCode);
  EXPECT_EQ(Creg(1)->address(), 0xdead'beef);
}

// No A extension.
// Rule: CHERIoT Ibex has no A extension; AMO, LR and SC are illegal.
// Program: lr.w x1, (x2) (0x100120af), with c2 a memory root at 0x3000.
// Before (upstream): decoded and executed as a load-reserved.
// Expected: illegal instruction (mcause 2), x1 unchanged.
TEST_F(CheriotStepTest, LrIsIllegal) {
  Creg(1)->set_address(0xdead'beef);
  Creg(2)->ResetMemoryRoot();
  Creg(2)->set_address(kData);
  Put32(kCode, 0x1001'20af);  // lr.w x1, (x2)
  Step();
  ExpectIllegal(kCode);
  EXPECT_EQ(Creg(1)->address(), 0xdead'beef);
}

// The Ibex CSR set: no mccsr.
// Rule: CHERIoT-Sail defines mccsr (0xBC0); CHERIoT Ibex does not implement it.
// Program: csrr x1, mccsr (0xbc0020f3).
// Before (upstream): mccsr was read without a trap.
// Expected: illegal instruction (mcause 2).
TEST_F(CheriotStepTest, MccsrIsIllegal) {
  Put32(kCode, 0xbc00'20f3);  // csrr x1, mccsr
  Step();
  ExpectIllegal(kCode);
}

// The Ibex CSR set: unconfigured performance counters read 0.
// Rule: CHERIoT Ibex implements mcountinhibit and mhpmcounter3-31; counters
// that are not configured read 0.
// Program: csrr x1, mhpmcounter3 (0xb03020f3), x1 preset to 0xdeadbeef.
// Before (upstream): mhpmcounter3 did not exist.
// Expected: no trap, x1 = 0.
TEST_F(CheriotStepTest, MhpmcounterReadsZero) {
  Creg(1)->set_address(0xdead'beef);
  Put32(kCode, 0xb030'20f3);  // csrr x1, mhpmcounter3
  Step();
  ExpectNoTrap(kCode + 4);
  EXPECT_EQ(Creg(1)->address(), 0);
}

// PMP CSRs are illegal in CHERIoT mode.
// Rule: "... PMP CSRs, as they are illegal in CHERIoT mode." (CHERIoT Ibex
// documentation).
// Program: PCC with ASR; csrr x1, pmpaddr0 (0x3b0020f3).
// Before (upstream): no illegal instruction was raised.
// Expected: illegal instruction (mcause 2).
TEST_F(CheriotStepTest, PmpCsrIsIllegal) {
  Put32(kCode, 0x3b00'20f3);  // csrr x1, pmpaddr0
  Step();
  ExpectIllegal(kCode);
}

// Stack high-water mark for a store across a word boundary.
// Rule: CHERIoT Ibex splits a misaligned store into two bus requests and each
// updates mshwm. (The CHERIoT ISA uses only the address of the store, so this
// is an Ibex configuration choice.)
// Set-up: mshwmb = 0x1000, mshwm = 0x2000; a 4-byte store to 0x0ffe covers
// 0x0ffe-0x1001, so its second word (0x1000) is inside [mshwmb, mshwm).
// Before (upstream): only 0x0ffe was compared; it is below mshwmb, so mshwm
// stayed 0x2000.
// Expected: mshwm = 0x1000.
TEST_F(CheriotStepTest, MisalignedStoreUpdatesMshwmForSecondWord) {
  auto* mshwmb = state_->csr_set()->GetCsr("mshwmb").value();
  auto* mshwm = state_->csr_set()->GetCsr("mshwm").value();
  mshwmb->Write(0x1000u);
  mshwm->Write(0x2000u);
  auto* db = state_->db_factory()->Allocate<uint32_t>(1);
  db->Set<uint32_t>(0, 0);
  state_->StoreMemory(nullptr, 0x0ffe, db);
  db->DecRef();
  EXPECT_EQ(mshwm->AsUint32(), 0x1000u);
}

}  // namespace
