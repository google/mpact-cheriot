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

#include "cheriot/cheriot_top.h"

#include <cstdint>
#include <memory>

#include "absl/strings/str_cat.h"
#include "cheriot/cheriot_decoder.h"
#include "cheriot/cheriot_state.h"
#include "cheriot/riscv_cheriot_register_aliases.h"
#include "googlemock/include/gmock/gmock.h"
#include "mpact/sim/generic/register.h"
#include "mpact/sim/util/memory/tagged_flat_demand_memory.h"

namespace mpact::sim::cheriot {
namespace {

// Every capability, integer and ABI name refers to the state's own register.
TEST(CheriotTopTest, AliasesNameTheStateRegisters) {
  util::TaggedFlatDemandMemory memory(8);
  CheriotState state("test", &memory);
  generic::RegisterBase* c[32];
  for (int i = 0; i < 32; ++i) {
    c[i] = state.registers()->at(absl::StrCat("c", i));
  }
  CheriotDecoder decoder(&state, &memory);
  CheriotTop top("test", &state, &decoder);
  for (int i = 0; i < 32; ++i) {
    EXPECT_EQ(state.registers()->at(absl::StrCat("c", i)), c[i]) << i;
    EXPECT_EQ(state.registers()->at(absl::StrCat("x", i)), c[i]) << i;
    EXPECT_EQ(state.registers()->at(kCRegisterAliases[i]), c[i]) << i;
    EXPECT_EQ(state.registers()->at(kXRegisterAliases[i]), c[i]) << i;
  }
}

// Deleting the top releases its action points and their callbacks.
TEST(CheriotTopTest, ReleasesActionOnDestruction) {
  util::TaggedFlatDemandMemory memory(8);
  CheriotState state("test", &memory);
  CheriotDecoder decoder(&state, &memory);
  std::weak_ptr<int> observer;
  {
    CheriotTop top("test", &state, &decoder);
    const uint32_t nop = 0x00000013;
    ASSERT_TRUE(top.WriteMemory(0x1000, &nop, sizeof(nop)).ok());
    auto token = std::make_shared<int>(1);
    observer = token;
    ASSERT_TRUE(top.SetActionPoint(0x1000, [token](uint64_t, int) {}).ok());
    token.reset();
    EXPECT_FALSE(observer.expired());
  }
  EXPECT_TRUE(observer.expired());
}

}  // namespace
}  // namespace mpact::sim::cheriot
