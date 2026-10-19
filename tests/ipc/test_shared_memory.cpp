// Stage 9: SharedMemoryRegion lifecycle (single process, two mappings).
#include "ipc/shared_memory.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <utility>

using mde::ipc::SharedMemoryRegion;
using Mode = SharedMemoryRegion::Mode;

namespace {
std::string uniq(const char* tag) { return SharedMemoryRegion::make_unique_name(tag); }
} // namespace

TEST(SharedMemoryTest, CreateIsZeroFilledAndOpenSeesWrites) {
    const std::string name = uniq("shm_rw");
    SharedMemoryRegion a(name, 4096, Mode::Create);
    ASSERT_TRUE(a.valid()) << a.error();
    ASSERT_GE(a.size(), 4096u);
    auto* pa = static_cast<uint8_t*>(a.data());
    for (size_t i = 0; i < 4096; ++i) {
        ASSERT_EQ(pa[i], 0) << "fresh segment must be zero-filled";
    }
    std::memset(pa, 0xAB, 16);

    SharedMemoryRegion b(name, 4096, Mode::Open);
    ASSERT_TRUE(b.valid()) << b.error();
    EXPECT_NE(a.data(), b.data()) << "two distinct mappings of one segment";
    EXPECT_EQ(static_cast<uint8_t*>(b.data())[0], 0xAB);
    static_cast<uint8_t*>(b.data())[100] = 0x5C;
    EXPECT_EQ(pa[100], 0x5C);
}

TEST(SharedMemoryTest, ReadOnlyOpenSeesDataAndHandsOutNoMutablePointer) {
    const std::string name = uniq("shm_ro");
    SharedMemoryRegion a(name, 4096, Mode::Create);
    ASSERT_TRUE(a.valid()) << a.error();
    static_cast<uint8_t*>(a.data())[7] = 0x42;

    SharedMemoryRegion r(name, 4096, Mode::OpenReadOnly);
    ASSERT_TRUE(r.valid()) << r.error();
    EXPECT_TRUE(r.read_only());
    EXPECT_EQ(r.data(), nullptr) << "no mutable pointer to a read-only mapping";
    const auto* cp = static_cast<const uint8_t*>(static_cast<const SharedMemoryRegion&>(r).data());
    ASSERT_NE(cp, nullptr);
    EXPECT_EQ(cp[7], 0x42);
    static_cast<uint8_t*>(a.data())[8] = 0x43;
    EXPECT_EQ(cp[8], 0x43) << "read-only view is live, not a snapshot";
}

TEST(SharedMemoryTest, OpenMissingSegmentFailsCleanly) {
    SharedMemoryRegion r(uniq("shm_missing"), 4096, Mode::OpenReadOnly);
    EXPECT_FALSE(r.valid());
    EXPECT_FALSE(r.error().empty());
    EXPECT_EQ(r.data(), nullptr);
    EXPECT_EQ(r.size(), 0u);
}

TEST(SharedMemoryTest, OpenTooLargeAMinimumIsRejected) {
    const std::string name = uniq("shm_small");
    SharedMemoryRegion a(name, 4096, Mode::Create);
    ASSERT_TRUE(a.valid()) << a.error();
    // 1 MiB is larger than any page rounding of a 4 KiB segment.
    SharedMemoryRegion r(name, 1u << 20, Mode::OpenReadOnly);
    EXPECT_FALSE(r.valid());
    EXPECT_NE(r.error().find("too small"), std::string::npos) << r.error();
}

TEST(SharedMemoryTest, SegmentIsGoneAfterCreatorDestroyed) {
    const std::string name = uniq("shm_gone");
    {
        SharedMemoryRegion a(name, 4096, Mode::Create);
        ASSERT_TRUE(a.valid()) << a.error();
        SharedMemoryRegion b(name, 4096, Mode::OpenReadOnly);
        ASSERT_TRUE(b.valid());
    }
    // POSIX: the creator unlinked the name. Windows: last handle closed.
    SharedMemoryRegion c(name, 4096, Mode::OpenReadOnly);
    EXPECT_FALSE(c.valid());
}

TEST(SharedMemoryTest, ExistingMappingSurvivesCreatorTeardownOnPosixOnly) {
#if defined(_WIN32)
    GTEST_SKIP() << "Windows: a named mapping lives until its last handle closes, in every process; no unlink step exists";
#else
    const std::string name = uniq("shm_survive");
    SharedMemoryRegion r;
    {
        SharedMemoryRegion a(name, 4096, Mode::Create);
        ASSERT_TRUE(a.valid());
        static_cast<uint8_t*>(a.data())[0] = 0x99;
        r = SharedMemoryRegion(name, 4096, Mode::OpenReadOnly);
        ASSERT_TRUE(r.valid());
    }
    // Name is unlinked but the open mapping stays valid until munmap.
    EXPECT_EQ(static_cast<const uint8_t*>(static_cast<const SharedMemoryRegion&>(r).data())[0], 0x99);
#endif
}

TEST(SharedMemoryTest, CreateOverStaleSegmentPlatformBehaviour) {
    const std::string name = uniq("shm_stale");
    SharedMemoryRegion first(name, 4096, Mode::Create);
    ASSERT_TRUE(first.valid()) << first.error();
    static_cast<uint8_t*>(first.data())[0] = 0x11;
    SharedMemoryRegion second(name, 4096, Mode::Create);
#if defined(_WIN32)
    // Windows cannot remove a name that is still held: refuse rather than
    // silently attach to someone else's segment.
    EXPECT_FALSE(second.valid());
#else
    // POSIX: stale-segment cleanup unlinks the old name and makes a fresh,
    // zero-filled segment; the first mapping is orphaned but still valid.
    ASSERT_TRUE(second.valid()) << second.error();
    EXPECT_EQ(static_cast<uint8_t*>(second.data())[0], 0);
    EXPECT_EQ(static_cast<uint8_t*>(first.data())[0], 0x11);
#endif
}

TEST(SharedMemoryTest, UnlinkRemovesNameOnPosix) {
    const std::string name = uniq("shm_unlink");
    SharedMemoryRegion a(name, 4096, Mode::Create);
    ASSERT_TRUE(a.valid());
    SharedMemoryRegion::unlink(name);
    SharedMemoryRegion b(name, 4096, Mode::OpenReadOnly);
#if defined(_WIN32)
    EXPECT_TRUE(b.valid()) << "Windows: unlink is a documented no-op";
#else
    EXPECT_FALSE(b.valid());
#endif
}

TEST(SharedMemoryTest, InvalidNamesAndSizesAreRejected) {
    EXPECT_FALSE(SharedMemoryRegion("", 4096, Mode::Create).valid());
    EXPECT_FALSE(SharedMemoryRegion("has/slash", 4096, Mode::Create).valid());
    EXPECT_FALSE(SharedMemoryRegion("has space", 4096, Mode::Create).valid());
    EXPECT_FALSE(SharedMemoryRegion(std::string(300, 'a'), 4096, Mode::Create).valid());
    EXPECT_FALSE(SharedMemoryRegion(uniq("shm_zero"), 0, Mode::Create).valid());
}

TEST(SharedMemoryTest, UniqueNamesDoNotCollide) {
    std::set<std::string> seen;
    for (int i = 0; i < 1000; ++i) {
        EXPECT_TRUE(seen.insert(uniq("u")).second);
    }
}

TEST(SharedMemoryTest, MoveTransfersOwnershipAndKeepsMappingAlive) {
    const std::string name = uniq("shm_move");
    SharedMemoryRegion a(name, 4096, Mode::Create);
    ASSERT_TRUE(a.valid());
    static_cast<uint8_t*>(a.data())[0] = 0x77;
    void* p = a.data();
    SharedMemoryRegion b(std::move(a));
    EXPECT_FALSE(a.valid());
    ASSERT_TRUE(b.valid());
    EXPECT_EQ(b.data(), p);
    EXPECT_EQ(static_cast<uint8_t*>(b.data())[0], 0x77);
    SharedMemoryRegion c;
    c = std::move(b);
    EXPECT_TRUE(c.valid());
    EXPECT_FALSE(b.valid());
    SharedMemoryRegion peer(name, 4096, Mode::OpenReadOnly);
    EXPECT_TRUE(peer.valid()) << "moved-to region still owns the segment";
}
