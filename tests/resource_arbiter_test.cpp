#include <catch2/catch_test_macros.hpp>

#include <kernel/resource.hpp>
#include <kernel/resource_arbiter.hpp>

using namespace kernel;
using kernel::resource::ConflictsWithReserved;
using kernel::resource::RangesOverlap;
using kernel::resource::TryReserveAlternative;

namespace {

IoResourceDescriptor MakeDesc(ResourceType type, uint32_t start, uint32_t length, ResourceShare share = ResourceShare::DeviceExclusive) {
  IoResourceDescriptor d;
  d.type = type;
  d.share = share;
  d.option = ResourceOption::Fixed;
  d.start = start;
  d.end = start + (length ? length - 1 : 0);
  d.length = length;
  d.alignment = 1;
  return d;
}

CmPartialResourceDescriptor MakeCm(ResourceType type, uint32_t start, uint32_t length, ResourceShare share = ResourceShare::DeviceExclusive) {
  CmPartialResourceDescriptor c;
  c.type = type;
  c.share = share;
  c.flags = 0;
  c.start = start;
  c.length = length;
  return c;
}

// Emulates KE_RES_FindAssigned over a granted list: the index-th descriptor of
// the given type, or null.
const CmPartialResourceDescriptor *FindAssigned(const CmResourceList &grant, ResourceType type, size_t index) {
  size_t seen = 0;
  for (auto it = grant.descriptors.begin(); it != grant.descriptors.end(); ++it) {
    if (it->type != type) continue;
    if (seen == index) return *it;
    ++seen;
  }
  return nullptr;
}

}// namespace

TEST_CASE("RangesOverlap detects intersecting inclusive ranges", "[resource]") {
  REQUIRE(RangesOverlap(0x1F0, 0x1F7, 0x1F4, 0x1FA));// partial overlap
  REQUIRE(RangesOverlap(0, 7, 7, 10));               // touching endpoints
  REQUIRE(RangesOverlap(0, 15, 4, 8));               // fully contained
  REQUIRE_FALSE(RangesOverlap(0, 7, 8, 15));         // adjacent, no overlap
  REQUIRE_FALSE(RangesOverlap(0x1F0, 0x1F7, 0x3F6, 0x3F6));
}

TEST_CASE("A single controller reserves its fixed ranges cleanly", "[resource]") {
  IoResourceList alt;
  IoResourceDescriptor io = MakeDesc(ResourceType::Port, 0x1F0, 8);
  IoResourceDescriptor ctrl = MakeDesc(ResourceType::Port, 0x3F6, 1);
  IoResourceDescriptor irq = MakeDesc(ResourceType::Interrupt, 14, 1);
  alt.descriptors.push_back(&io);
  alt.descriptors.push_back(&ctrl);
  alt.descriptors.push_back(&irq);

  common::DoubleList<CmPartialResourceDescriptor> reserved;// empty

  CmPartialResourceDescriptor pool[4];
  size_t used = 0;
  auto alloc = [&]() -> CmPartialResourceDescriptor * {
    return used < 4 ? &pool[used++] : nullptr;
  };

  CmResourceList grant;
  REQUIRE_FALSE(TryReserveAlternative(alt, reserved, grant, alloc));
  REQUIRE(grant.descriptors.size() == 3);

  const auto *port0 = FindAssigned(grant, ResourceType::Port, 0);
  const auto *port1 = FindAssigned(grant, ResourceType::Port, 1);
  const auto *intr0 = FindAssigned(grant, ResourceType::Interrupt, 0);
  REQUIRE(port0 != nullptr);
  REQUIRE(port0->start == 0x1F0);
  REQUIRE(port0->length == 8);
  REQUIRE(port1 != nullptr);
  REQUIRE(port1->start == 0x3F6);
  REQUIRE(intr0 != nullptr);
  REQUIRE(intr0->start == 14);
}

TEST_CASE("Two non-overlapping controllers both reserve", "[resource]") {
  // Primary
  IoResourceList primary;
  IoResourceDescriptor pIo = MakeDesc(ResourceType::Port, 0x1F0, 8);
  IoResourceDescriptor pIrq = MakeDesc(ResourceType::Interrupt, 14, 1);
  primary.descriptors.push_back(&pIo);
  primary.descriptors.push_back(&pIrq);

  common::DoubleList<CmPartialResourceDescriptor> reserved;// empty
  CmPartialResourceDescriptor poolA[4];
  size_t usedA = 0;
  auto allocA = [&]() -> CmPartialResourceDescriptor * { return usedA < 4 ? &poolA[usedA++] : nullptr; };
  CmResourceList grantA;
  REQUIRE_FALSE(TryReserveAlternative(primary, reserved, grantA, allocA));

  // Secondary reserved against the primary's grant.
  IoResourceList secondary;
  IoResourceDescriptor sIo = MakeDesc(ResourceType::Port, 0x170, 8);
  IoResourceDescriptor sIrq = MakeDesc(ResourceType::Interrupt, 15, 1);
  secondary.descriptors.push_back(&sIo);
  secondary.descriptors.push_back(&sIrq);

  CmPartialResourceDescriptor poolB[4];
  size_t usedB = 0;
  auto allocB = [&]() -> CmPartialResourceDescriptor * { return usedB < 4 ? &poolB[usedB++] : nullptr; };
  CmResourceList grantB;
  REQUIRE_FALSE(TryReserveAlternative(secondary, grantA.descriptors, grantB, allocB));
  REQUIRE(grantB.descriptors.size() == 2);
}

TEST_CASE("Overlapping I/O range is refused and reserves nothing", "[resource]") {
  common::DoubleList<CmPartialResourceDescriptor> reserved;
  CmPartialResourceDescriptor held = MakeCm(ResourceType::Port, 0x1F0, 8);// [0x1F0,0x1F7]
  reserved.push_back(&held);

  IoResourceList alt;
  IoResourceDescriptor overlapping = MakeDesc(ResourceType::Port, 0x1F4, 4);// [0x1F4,0x1F7]
  alt.descriptors.push_back(&overlapping);

  CmPartialResourceDescriptor pool[4];
  size_t used = 0;
  auto alloc = [&]() -> CmPartialResourceDescriptor * { return used < 4 ? &pool[used++] : nullptr; };
  CmResourceList grant;
  REQUIRE(TryReserveAlternative(alt, reserved, grant, alloc));
  REQUIRE(grant.descriptors.empty());
  REQUIRE(used == 0);
}

TEST_CASE("Shared IRQ coexists but exclusive conflicts", "[resource]") {
  SECTION("Two Shared interrupts on the same vector do not conflict") {
    common::DoubleList<CmPartialResourceDescriptor> reserved;
    CmPartialResourceDescriptor held = MakeCm(ResourceType::Interrupt, 14, 1, ResourceShare::Shared);
    reserved.push_back(&held);

    IoResourceDescriptor shared = MakeDesc(ResourceType::Interrupt, 14, 1, ResourceShare::Shared);
    REQUIRE_FALSE(ConflictsWithReserved(&shared, reserved));
  }

  SECTION("An exclusive request on a shared-held vector conflicts") {
    common::DoubleList<CmPartialResourceDescriptor> reserved;
    CmPartialResourceDescriptor held = MakeCm(ResourceType::Interrupt, 14, 1, ResourceShare::Shared);
    reserved.push_back(&held);

    IoResourceDescriptor exclusive = MakeDesc(ResourceType::Interrupt, 14, 1, ResourceShare::DeviceExclusive);
    REQUIRE(ConflictsWithReserved(&exclusive, reserved));
  }

  SECTION("A shared request on an exclusively-held vector conflicts") {
    common::DoubleList<CmPartialResourceDescriptor> reserved;
    CmPartialResourceDescriptor held = MakeCm(ResourceType::Interrupt, 14, 1, ResourceShare::DeviceExclusive);
    reserved.push_back(&held);

    IoResourceDescriptor shared = MakeDesc(ResourceType::Interrupt, 14, 1, ResourceShare::Shared);
    REQUIRE(ConflictsWithReserved(&shared, reserved));
  }

  SECTION("Different resource types never conflict") {
    common::DoubleList<CmPartialResourceDescriptor> reserved;
    CmPartialResourceDescriptor held = MakeCm(ResourceType::Port, 14, 1);
    reserved.push_back(&held);

    IoResourceDescriptor irq = MakeDesc(ResourceType::Interrupt, 14, 1);
    REQUIRE_FALSE(ConflictsWithReserved(&irq, reserved));
  }
}

TEST_CASE("A second identical exclusive ATA channel claim is refused", "[resource]") {
  // Same shape bus_isa reports for a legacy ATA channel: command block,
  // control block, shared IRQ.
  auto makeAtaAlternative = [](IoResourceList &alt, IoResourceDescriptor (&descs)[3]) {
    descs[0] = MakeDesc(ResourceType::Port, 0x1F0, 8);
    descs[1] = MakeDesc(ResourceType::Port, 0x3F6, 1);
    descs[2] = MakeDesc(ResourceType::Interrupt, 14, 1, ResourceShare::Shared);
    for (auto &d: descs) alt.descriptors.push_back(&d);
  };

  IoResourceList first;
  IoResourceDescriptor firstDescs[3];
  makeAtaAlternative(first, firstDescs);
  common::DoubleList<CmPartialResourceDescriptor> reserved;
  CmPartialResourceDescriptor poolA[4];
  size_t usedA = 0;
  auto allocA = [&]() -> CmPartialResourceDescriptor * { return usedA < 4 ? &poolA[usedA++] : nullptr; };
  CmResourceList grantA;
  REQUIRE_FALSE(TryReserveAlternative(first, reserved, grantA, allocA));
  REQUIRE(grantA.descriptors.size() == 3);

  IoResourceList second;
  IoResourceDescriptor secondDescs[3];
  makeAtaAlternative(second, secondDescs);
  CmPartialResourceDescriptor poolB[4];
  size_t usedB = 0;
  auto allocB = [&]() -> CmPartialResourceDescriptor * { return usedB < 4 ? &poolB[usedB++] : nullptr; };
  CmResourceList grantB;
  const auto status = TryReserveAlternative(second, grantA.descriptors, grantB, allocB);
  REQUIRE(status == KernelError::ResourceConflict);
  REQUIRE(grantB.descriptors.empty());
  REQUIRE(usedB == 0);
}

namespace {
IoResourceDescriptor MakeRange(ResourceType type, uint32_t min, uint32_t max, uint32_t length, uint32_t alignment,
                               ResourceOption option = ResourceOption::Preferred) {
  IoResourceDescriptor d;
  d.type = type;
  d.option = option;
  d.start = min;
  d.end = max;
  d.length = length;
  d.alignment = alignment;
  return d;
}

struct Pool {
  CmPartialResourceDescriptor nodes[8];
  size_t used = 0;
  size_t limit = 8;
  size_t released = 0;
  auto Alloc() {
    return [this]() -> CmPartialResourceDescriptor * { return used < limit ? &nodes[used++] : nullptr; };
  }
  auto Release() {
    return [this](CmPartialResourceDescriptor *) { ++released; };
  }
};
}// namespace

using kernel::resource::FindFree;
using kernel::resource::TryAssignAlternative;

TEST_CASE("FindFree searches an aligned range and skips conflicts", "[resource][arbiter]") {
  common::DoubleList<CmPartialResourceDescriptor> reserved, picked;
  uint32_t value = 0;

  SECTION("aligned search") {
    auto d = MakeRange(ResourceType::Port, 0x305, 0x33F, 16, 16);
    REQUIRE(FindFree(&d, reserved, picked, value));
    REQUIRE(value == 0x310);
  }
  SECTION("skips past a conflict") {
    CmPartialResourceDescriptor held = MakeCm(ResourceType::Port, 0x300, 0x18);// [0x300,0x317]
    reserved.push_back(&held);
    auto d = MakeRange(ResourceType::Port, 0x300, 0x33F, 16, 16);
    REQUIRE(FindFree(&d, reserved, picked, value));
    REQUIRE(value == 0x320);
  }
  SECTION("range too small once conflicts are removed") {
    CmPartialResourceDescriptor held = MakeCm(ResourceType::Port, 0x300, 0x30);
    reserved.push_back(&held);
    auto d = MakeRange(ResourceType::Port, 0x300, 0x33F, 32, 16);
    REQUIRE_FALSE(FindFree(&d, reserved, picked, value));
  }
  SECTION("overflow near the top of the address space") {
    CmPartialResourceDescriptor held = MakeCm(ResourceType::Memory, 0xFFFFF000u, 0x1000);
    reserved.push_back(&held);
    auto d = MakeRange(ResourceType::Memory, 0xFFFF0000u, 0xFFFFFFFFu, 0x1000, 0x1000);
    REQUIRE(FindFree(&d, reserved, picked, value));
    REQUIRE(value == 0xFFFF0000u);
    CmPartialResourceDescriptor low = MakeCm(ResourceType::Memory, 0xFFFF0000u, 0xF000);
    reserved.push_back(&low);
    REQUIRE_FALSE(FindFree(&d, reserved, picked, value));
  }
}

TEST_CASE("Choice groups: Preferred first, IRQ from a set", "[resource][arbiter]") {
  common::DoubleList<CmPartialResourceDescriptor> reserved;
  CmPartialResourceDescriptor held = MakeCm(ResourceType::Interrupt, 10, 1);
  reserved.push_back(&held);

  IoResourceList alt;
  auto p = MakeDesc(ResourceType::Interrupt, 10, 1);
  p.option = ResourceOption::Preferred;
  auto a1 = MakeDesc(ResourceType::Interrupt, 5, 1);
  a1.option = ResourceOption::Alternative;
  auto a2 = MakeDesc(ResourceType::Interrupt, 11, 1);
  a2.option = ResourceOption::Alternative;
  alt.descriptors.push_back(&p);
  alt.descriptors.push_back(&a1);
  alt.descriptors.push_back(&a2);

  Pool pool;
  CmResourceList grant;
  REQUIRE_FALSE(TryAssignAlternative(alt, reserved, grant, pool.Alloc(), pool.Release()));
  REQUIRE(grant.descriptors.size() == 1);
  REQUIRE(FindAssigned(grant, ResourceType::Interrupt, 0)->start == 5);

  SECTION("Preferred wins when free") {
    common::DoubleList<CmPartialResourceDescriptor> none;
    Pool pool2;
    CmResourceList grant2;
    REQUIRE_FALSE(TryAssignAlternative(alt, none, grant2, pool2.Alloc(), pool2.Release()));
    REQUIRE(FindAssigned(grant2, ResourceType::Interrupt, 0)->start == 10);
  }
}

TEST_CASE("Two descriptors in one alternative do not collide", "[resource][arbiter]") {
  common::DoubleList<CmPartialResourceDescriptor> reserved;
  IoResourceList alt;
  auto r1 = MakeRange(ResourceType::Port, 0x300, 0x33F, 16, 16);
  auto r2 = MakeRange(ResourceType::Port, 0x300, 0x33F, 16, 16);
  auto i1 = MakeRange(ResourceType::Interrupt, 3, 5, 1, 1);
  auto i2 = MakeRange(ResourceType::Interrupt, 3, 5, 1, 1);
  for (auto *d: {&r1, &r2, &i1, &i2}) alt.descriptors.push_back(d);
  Pool pool;
  CmResourceList grant;
  REQUIRE_FALSE(TryAssignAlternative(alt, reserved, grant, pool.Alloc(), pool.Release()));
  REQUIRE(FindAssigned(grant, ResourceType::Port, 0)->start == 0x300);
  REQUIRE(FindAssigned(grant, ResourceType::Port, 1)->start == 0x310);
  REQUIRE(FindAssigned(grant, ResourceType::Interrupt, 0)->start == 3);
  REQUIRE(FindAssigned(grant, ResourceType::Interrupt, 1)->start == 4);
  REQUIRE(FindAssigned(grant, ResourceType::Port, 0)->translatedStart == 0x300);
}

TEST_CASE("Partial fit rolls back; next alternative is tried", "[resource][arbiter]") {
  common::DoubleList<CmPartialResourceDescriptor> reserved;
  CmPartialResourceDescriptor irq = MakeCm(ResourceType::Interrupt, 9, 1);
  reserved.push_back(&irq);

  IoResourceList first;// ports fit, IRQ 9 does not
  auto f1 = MakeRange(ResourceType::Port, 0x300, 0x33F, 16, 16);
  auto f2 = MakeDesc(ResourceType::Interrupt, 9, 1);
  first.descriptors.push_back(&f1);
  first.descriptors.push_back(&f2);

  IoResourceList second;
  auto s1 = MakeRange(ResourceType::Port, 0x340, 0x37F, 16, 16);
  auto s2 = MakeDesc(ResourceType::Interrupt, 11, 1);
  second.descriptors.push_back(&s1);
  second.descriptors.push_back(&s2);

  Pool pool;
  CmResourceList grant;
  REQUIRE(TryAssignAlternative(first, reserved, grant, pool.Alloc(), pool.Release()) == KernelError::ResourceConflict);
  REQUIRE(grant.descriptors.empty());
  REQUIRE(pool.released == 1);

  REQUIRE_FALSE(TryAssignAlternative(second, reserved, grant, pool.Alloc(), pool.Release()));
  REQUIRE(FindAssigned(grant, ResourceType::Port, 0)->start == 0x340);
  REQUIRE(FindAssigned(grant, ResourceType::Interrupt, 0)->start == 11);

  SECTION("allocator failure reports OutOfMemory and rolls back") {
    Pool tiny;
    tiny.limit = 1;
    CmResourceList g;
    REQUIRE(TryAssignAlternative(second, reserved, g, tiny.Alloc(), tiny.Release()) == KernelError::OutOfMemory);
    REQUIRE(g.descriptors.empty());
    REQUIRE(tiny.released == 1);
  }
}

TEST_CASE("Released values can be reused", "[resource][arbiter]") {
  IoResourceList alt;
  auto r = MakeRange(ResourceType::Port, 0x300, 0x30F, 16, 16);
  alt.descriptors.push_back(&r);

  Pool pool;
  CmResourceList a;
  common::DoubleList<CmPartialResourceDescriptor> none;
  REQUIRE_FALSE(TryAssignAlternative(alt, none, a, pool.Alloc(), pool.Release()));

  CmResourceList b;
  REQUIRE(TryAssignAlternative(alt, a.descriptors, b, pool.Alloc(), pool.Release()) == KernelError::ResourceConflict);
  a.descriptors.clear();// released
  REQUIRE_FALSE(TryAssignAlternative(alt, a.descriptors, b, pool.Alloc(), pool.Release()));
  REQUIRE(FindAssigned(b, ResourceType::Port, 0)->start == 0x300);
}

TEST_CASE("Empty alternative reserves an empty grant", "[resource]") {
  const IoResourceList alt;// no descriptors
  const common::DoubleList<CmPartialResourceDescriptor> reserved;
  auto alloc = []() -> CmPartialResourceDescriptor * { return nullptr; };
  CmResourceList grant;
  REQUIRE_FALSE(TryReserveAlternative(alt, reserved, grant, alloc));
  REQUIRE(grant.descriptors.empty());
}

namespace {
IoResourceDescriptor MakePort(uint32_t start, uint32_t length, uint16_t flags) {
  IoResourceDescriptor d = MakeDesc(ResourceType::Port, start, length);
  d.flags = flags;
  return d;
}

CmPartialResourceDescriptor MakeCmPort(uint32_t start, uint32_t length, uint16_t flags) {
  CmPartialResourceDescriptor c = MakeCm(ResourceType::Port, start, length);
  c.flags = flags;
  return c;
}

// Both directions: `a` requested against `b` held, and `b` against `a`.
bool ConflictsEitherWay(uint32_t aStart, uint32_t aLength, uint16_t aFlags, uint32_t bStart, uint32_t bLength, uint16_t bFlags) {
  common::DoubleList<CmPartialResourceDescriptor> heldA, heldB;
  CmPartialResourceDescriptor a = MakeCmPort(aStart, aLength, aFlags), b = MakeCmPort(bStart, bLength, bFlags);
  heldA.push_back(&a);
  heldB.push_back(&b);
  const IoResourceDescriptor wantA = MakePort(aStart, aLength, aFlags), wantB = MakePort(bStart, bLength, bFlags);
  const bool ab = ConflictsWithReserved(&wantA, heldB);
  const bool ba = ConflictsWithReserved(&wantB, heldA);
  REQUIRE(ab == ba);
  heldA.clear();
  heldB.clear();
  return ab;
}

constexpr uint16_t k10Bit = resource_flags::kPortDecode10Bit;
constexpr uint16_t kPositive = resource_flags::kPortPositiveDecode;
}// namespace

TEST_CASE("ISA 10-bit decode conflicts with its 0x400 aliases, symmetrically", "[resource][arbiter][isa]") {
  SECTION("a 10-bit LPT2 collides with the 16-bit ISA PnP write-data port 0xA79") {
    REQUIRE(ConflictsEitherWay(0x278, 8, k10Bit, 0xA79, 1, 0));
  }
  SECTION("two 10-bit ranges collide modulo 0x400") {
    REQUIRE(ConflictsEitherWay(0x220, 0x10, k10Bit, 0x622, 2, k10Bit));
  }
  SECTION("an alias that wraps past 0x3FF still collides") {
    REQUIRE(ConflictsEitherWay(0x3FC, 8, k10Bit, 0x802, 1, 0));
  }
  SECTION("a range of 0x400 ports or more covers every alias") {
    REQUIRE(ConflictsEitherWay(0x1000, 0x400, 0, 0x2F8, 8, k10Bit));
  }
  SECTION("non-overlapping residues do not collide") {
    REQUIRE_FALSE(ConflictsEitherWay(0x278, 8, k10Bit, 0xA80, 8, 0));
    REQUIRE_FALSE(ConflictsEitherWay(0x278, 8, k10Bit, 0x670, 8, k10Bit));
  }
}

TEST_CASE("Ports without 10-bit decode keep exact overlap semantics", "[resource][arbiter][isa]") {
  REQUIRE_FALSE(ConflictsEitherWay(0x279, 1, 0, 0xA79, 1, 0));
  REQUIRE(ConflictsEitherWay(0x278, 8, 0, 0x279, 1, 0));
  SECTION("10-bit flags never alias memory") {
    common::DoubleList<CmPartialResourceDescriptor> held;
    CmPartialResourceDescriptor mem = MakeCm(ResourceType::Memory, 0xD0400, 0x10);
    mem.flags = k10Bit;
    held.push_back(&mem);
    IoResourceDescriptor want = MakeDesc(ResourceType::Memory, 0xD0000, 0x10);
    want.flags = k10Bit;
    REQUIRE_FALSE(ConflictsWithReserved(&want, held));
    held.clear();
  }
}

TEST_CASE("A positively decoded PCI BAR is not blocked by ISA aliases", "[resource][arbiter][isa]") {
  REQUIRE_FALSE(ConflictsEitherWay(0x220, 0x10, k10Bit, 0xC200, 0x100, kPositive));
  REQUIRE(ConflictsEitherWay(0x220, 0x10, k10Bit, 0x220, 0x10, kPositive));
}

TEST_CASE("Shared ranges still coexist across an alias", "[resource][arbiter][isa]") {
  common::DoubleList<CmPartialResourceDescriptor> held;
  CmPartialResourceDescriptor lpt = MakeCmPort(0x278, 8, k10Bit);
  lpt.share = ResourceShare::Shared;
  held.push_back(&lpt);
  IoResourceDescriptor want = MakePort(0xA79, 1, 0);
  want.share = ResourceShare::Shared;
  REQUIRE_FALSE(ConflictsWithReserved(&want, held));
  held.clear();
}

TEST_CASE("bus_isa's exclusive ISA PnP ports refuse a 10-bit LPT2 grant in either order", "[resource][arbiter][isa]") {
  IoResourceList isaAlt;
  auto read = MakePort(0x203, 1, 0);
  auto address = MakePort(0x279, 1, 0);
  auto writeData = MakePort(0xA79, 1, 0);
  for (auto *d: {&read, &address, &writeData}) isaAlt.descriptors.push_back(d);

  IoResourceList lptAlt;
  auto lpt = MakePort(0x278, 8, k10Bit);
  lptAlt.descriptors.push_back(&lpt);

  Pool pool;
  common::DoubleList<CmPartialResourceDescriptor> none;
  SECTION("bus_isa first") {
    CmResourceList isaGrant, lptGrant;
    REQUIRE_FALSE(TryAssignAlternative(isaAlt, none, isaGrant, pool.Alloc(), pool.Release()));
    REQUIRE(TryAssignAlternative(lptAlt, isaGrant.descriptors, lptGrant, pool.Alloc(), pool.Release()) == KernelError::ResourceConflict);
    REQUIRE(lptGrant.descriptors.empty());
    isaGrant.descriptors.clear();
  }
  SECTION("LPT2 first") {
    CmResourceList isaGrant, lptGrant;
    REQUIRE_FALSE(TryAssignAlternative(lptAlt, none, lptGrant, pool.Alloc(), pool.Release()));
    REQUIRE(FindAssigned(lptGrant, ResourceType::Port, 0)->flags == k10Bit);
    REQUIRE(TryAssignAlternative(isaAlt, lptGrant.descriptors, isaGrant, pool.Alloc(), pool.Release()) == KernelError::ResourceConflict);
    lptGrant.descriptors.clear();
  }
  SECTION("LPT1 at 0x378 and bus_isa both fit") {
    CmResourceList isaGrant, lptGrant;
    auto lpt1 = MakePort(0x378, 8, k10Bit);
    IoResourceList lpt1Alt;
    lpt1Alt.descriptors.push_back(&lpt1);
    REQUIRE_FALSE(TryAssignAlternative(isaAlt, none, isaGrant, pool.Alloc(), pool.Release()));
    REQUIRE_FALSE(TryAssignAlternative(lpt1Alt, isaGrant.descriptors, lptGrant, pool.Alloc(), pool.Release()));
    lpt1Alt.descriptors.clear();
    isaGrant.descriptors.clear();
    lptGrant.descriptors.clear();
  }
  isaAlt.descriptors.clear();
  lptAlt.descriptors.clear();
}

TEST_CASE("FindFree skips 10-bit aliases of held ports", "[resource][arbiter][isa]") {
  common::DoubleList<CmPartialResourceDescriptor> reserved, picked;
  CmPartialResourceDescriptor held = MakeCmPort(0x220, 0x10, 0);
  reserved.push_back(&held);
  uint32_t value = 0;
  SECTION("a 10-bit request moves past the alias") {
    auto d = MakeRange(ResourceType::Port, 0x620, 0x65F, 0x10, 0x10);
    d.flags = k10Bit;
    REQUIRE(FindFree(&d, reserved, picked, value));
    REQUIRE(value == 0x630);
  }
  SECTION("a full-decode request may use the alias address") {
    auto d = MakeRange(ResourceType::Port, 0x620, 0x65F, 0x10, 0x10);
    REQUIRE(FindFree(&d, reserved, picked, value));
    REQUIRE(value == 0x620);
  }
  reserved.clear();
}
