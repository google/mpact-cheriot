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

// The number of instreth.
// Rule: "0xC82 instreth: Upper 32 bits of instret, RV32 only." (RISC-V
// privileged ISA, counter CSRs); instreth is a read-only shadow of minstreth.
// Program: minstreth set to 0x1234; csrr x1, instreth (0xc82020f3), x1 preset
// to 0xdeadbeef; then csrr x1, 0x082 (0x082020f3).
// Before (upstream): instreth was CSR 0x082, so 0xC82 did not exist and 0x082
// read the counter.
// Expected: 0xC82 reads minstreth (0x1234); 0x082 is an illegal instruction.
TEST_F(CheriotStepTest, InstrethIsC82) {
  auto minstreth = state_->csr_set()->GetCsr("minstreth");
  CHECK_OK(minstreth.status());
  minstreth.value()->Set(0x1234u);
  Creg(1)->set_address(0xdead'beef);
  Put32(kCode, 0xc820'20f3);  // csrr x1, instreth
  Step();
  ExpectNoTrap(kCode + 4);
  EXPECT_EQ(Creg(1)->address(), 0x1234);
}

TEST_F(CheriotStepTest, Csr082IsIllegal) {
  Put32(kCode, 0x0820'20f3);  // csrr x1, 0x082
  Step();
  ExpectIllegal(kCode);
}

}  // namespace
