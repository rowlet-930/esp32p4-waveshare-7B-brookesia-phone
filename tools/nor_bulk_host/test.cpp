// Runs the real generated IDF WL_Flash.cpp and ff.c against simulated flash.
// Expected data is a separate logical byte array, independent of WL mapping.
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>
#include "WL_Flash.h"
#include "nor_erase_batch.h"
extern "C" {
#include "ff.h"
#include "diskio.h"
}

static bool batch;
bool nor_erase_batch_enabled() { return batch; }
bool nor_erase_batch_on_drive(unsigned drive) { return batch && drive == 0; }
void nor_erase_batch_set_enabled(bool value) { batch = value; }
static std::mt19937 rng(0x251208);
uint32_t esp_random() { return rng(); }
uint32_t esp_rom_crc32_le(uint32_t crc, const unsigned char *p, unsigned size) {
    while (size--) {
        crc ^= *p++;
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
    }
    return crc;
}

Partition::Partition(const esp_partition_t *p) : partition(p) {}
Partition::~Partition() {}
size_t Partition::get_flash_size() { return 0; }
size_t Partition::get_sector_size() { return 4096; }
bool Partition::is_readonly() { return false; }
esp_err_t Partition::erase_sector(size_t) { return ESP_FAIL; }
esp_err_t Partition::erase_range(size_t, size_t) { return ESP_FAIL; }
esp_err_t Partition::read(size_t, void *, size_t) { return ESP_FAIL; }
esp_err_t Partition::write(size_t, const void *, size_t) { return ESP_FAIL; }

struct PowerCut {};
struct Flash : Partition {
    std::vector<unsigned char> bytes;
    size_t block64 = 0, sector4 = 0;
    int cut_after = -1;
    bool tear = false;
    explicit Flash(size_t size) : Partition(nullptr), bytes(size, 0xff) {}
    size_t get_flash_size() override { return bytes.size(); }
    bool interrupt() { return cut_after >= 0 && cut_after-- == 0; }
    esp_err_t erase_sector(size_t sector) override { return erase_range(sector * 4096, 4096); }
    esp_err_t erase_range(size_t start, size_t size) override {
        assert(start % 4096 == 0 && size % 4096 == 0 && start + size <= bytes.size());
        if (interrupt()) {
            if (tear) std::fill(bytes.begin() + start, bytes.begin() + start + size / 2, 0xff);
            throw PowerCut{};
        }
        for (size_t p = start, left = size; left;) {
            const size_t n = p % 65536 == 0 && left >= 65536 ? 65536 : 4096;
            if (n == 65536) ++block64; else ++sector4;
            std::fill(bytes.begin() + p, bytes.begin() + p + n, 0xff);
            p += n; left -= n;
        }
        return ESP_OK;
    }
    esp_err_t write(size_t start, const void *data, size_t size) override {
        assert(start + size <= bytes.size());
        auto p = static_cast<const unsigned char *>(data);
        for (size_t offset = 0; offset < size;) {
            const size_t page = std::min(size - offset, 256 - (start + offset) % 256);
            const bool fail = interrupt();
            const size_t count = fail ? (tear ? page / 2 : 0) : page;
            for (size_t i = 0; i < count; ++i) {
                assert((bytes[start + offset + i] & p[offset + i]) == p[offset + i]);
                bytes[start + offset + i] &= p[offset + i];
            }
            if (fail) throw PowerCut{};
            offset += page;
        }
        return ESP_OK;
    }
    esp_err_t read(size_t start, void *data, size_t size) override {
        assert(start + size <= bytes.size());
        std::memcpy(data, bytes.data() + start, size);
        return ESP_OK;
    }
};

static wl_config_t config(size_t size) {
    wl_config_t c{};
    c.wl_partition_size = size; c.wl_page_size = 4096; c.flash_sector_size = 4096;
    c.wl_update_rate = 16; c.wl_pos_update_record_size = 16; c.version = 2; c.wl_temp_buff_size = 32;
    return c;
}
static std::unique_ptr<WL_Flash> mount(Flash &flash) {
    auto wl = std::make_unique<WL_Flash>(); auto c = config(flash.bytes.size());
    assert(wl->config(&c, &flash) == ESP_OK); assert(wl->init() == ESP_OK); return wl;
}
static void fill(std::vector<unsigned char> &bytes, uint32_t seed) {
    for (auto &b : bytes) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; b = seed; }
}
static void check(WL_Flash &wl, const std::vector<unsigned char> &expected) {
    std::vector<unsigned char> actual(expected.size());
    assert(wl.read(0, actual.data(), actual.size()) == ESP_OK); assert(actual == expected);
}

static void mapping_tests() {
    for (bool enabled : {false, true}) for (size_t capacity : {128U * 1024, 512U * 1024, 2U * 1024 * 1024}) {
        batch = enabled; Flash flash(capacity); auto wl = mount(flash);
        std::vector<unsigned char> expected(wl->get_flash_size()); fill(expected, 73);
        assert(wl->write(0, expected.data(), expected.size()) == ESP_OK);
        const size_t rounds = capacity == 128U * 1024 ? 2000 : 600;
        for (size_t round = 0; round < rounds; ++round) {
            const size_t max_count = std::min<size_t>(128, expected.size() / 4096);
            const size_t count = round % 7 == 0 ? 1 : 16 + rng() % (max_count - 15);
            const size_t first = rng() % (expected.size() / 4096 - count + 1);
            const size_t offset = first * 4096, size = count * 4096;
            assert(wl->erase_range(offset, size) == ESP_OK);
            std::fill(expected.begin() + offset, expected.begin() + offset + size, 0xff);
            check(*wl, expected); // Includes every logical byte OUTSIDE the erase request.
            std::vector<unsigned char> data(size); fill(data, round + 321);
            assert(wl->write(offset, data.data(), data.size()) == ESP_OK);
            std::copy(data.begin(), data.end(), expected.begin() + offset);
            check(*wl, expected);
            if (round % 17 == 0) { wl.reset(); wl = mount(flash); check(*wl, expected); }
        }
        if (enabled) assert(flash.block64 > 0);
        std::printf("mapping: bulk=%d capacity=%zu rounds=%zu blocks64=%zu sectors4=%zu PASS\n",
                    enabled, capacity, rounds, flash.block64, flash.sector4);
    }
}

static void power_cut_tests() {
    batch = true; Flash original(2 * 1024 * 1024); auto wl = mount(original);
    std::vector<unsigned char> expected(wl->get_flash_size()); fill(expected, 174);
    assert(wl->write(0, expected.data(), expected.size()) == ESP_OK); wl.reset();
    size_t interrupted = 0;
    for (bool torn : {false, true}) for (int cut = 0; cut < 300; ++cut) {
        Flash flash = original; auto test = mount(flash);
        flash.cut_after = cut; flash.tear = torn;
        const size_t offset = 3 * 4096, size = 128 * 4096;
        try { (void)test->erase_range(offset, size); } catch (const PowerCut &) { ++interrupted; }
        flash.cut_after = -1; test.reset(); test = mount(flash);
        std::vector<unsigned char> actual(expected.size());
        assert(test->read(0, actual.data(), actual.size()) == ESP_OK);
        assert(std::equal(actual.begin(), actual.begin() + offset, expected.begin()));
        assert(std::equal(actual.begin() + offset + size, actual.end(), expected.begin() + offset + size));
    }
    std::printf("power cuts: 600 scenarios, %zu interrupted/torn operations, unrelated data preserved PASS\n", interrupted);
}

static Flash *disk_flash;
static std::unique_ptr<WL_Flash> disk_wl;
static std::vector<unsigned char> sd(2 * 1024 * 1024, 0xff);
extern "C" {
PARTITION VolToPart[FF_VOLUMES] = {{0, 0}, {1, 0}};
DWORD get_fattime(void) { return (2026U - 1980) << 25 | 12U << 21 | 8U << 16; }
DSTATUS disk_initialize(BYTE) { return 0; }
DSTATUS disk_status(BYTE) { return 0; }
DRESULT disk_ioctl(BYTE drive, BYTE command, void *buffer) {
    if (command == GET_SECTOR_COUNT) *static_cast<LBA_t *>(buffer) = drive ? sd.size() / 512 : disk_wl->get_flash_size() / 4096;
    else if (command == GET_SECTOR_SIZE) *static_cast<WORD *>(buffer) = drive ? 512 : 4096;
    else if (command == GET_BLOCK_SIZE) *static_cast<DWORD *>(buffer) = 1;
    else if (command != CTRL_SYNC && command != CTRL_TRIM) return RES_PARERR;
    return RES_OK;
}
DRESULT disk_read(BYTE drive, BYTE *buffer, LBA_t sector, UINT count) {
    if (drive) { assert((sector + count) * 512 <= sd.size()); std::memcpy(buffer, sd.data() + sector * 512, count * 512); }
    else assert(disk_wl->read(sector * 4096, buffer, count * 4096) == ESP_OK);
    return RES_OK;
}
DRESULT disk_write(BYTE drive, const BYTE *buffer, LBA_t sector, UINT count) {
    if (drive) { assert((sector + count) * 512 <= sd.size()); std::memcpy(sd.data() + sector * 512, buffer, count * 512); }
    else { assert(disk_wl->erase_range(sector * 4096, count * 4096) == ESP_OK); assert(disk_wl->write(sector * 4096, buffer, count * 4096) == ESP_OK); }
    return RES_OK;
}
}

static void file_write(const char *name, const std::vector<unsigned char> &bytes, size_t chunk, bool append = false) {
    FIL f{}; assert(f_open(&f, name, FA_WRITE | (append ? FA_OPEN_APPEND : FA_CREATE_ALWAYS)) == FR_OK);
    for (size_t p = 0; p < bytes.size();) {
        UINT actual = 0, wanted = std::min(chunk, bytes.size() - p);
        assert(f_write(&f, bytes.data() + p, wanted, &actual) == FR_OK && actual == wanted); p += actual;
    }
    assert(f_sync(&f) == FR_OK); assert(f_close(&f) == FR_OK);
}
static void file_check(const char *name, const std::vector<unsigned char> &expected) {
    FIL f{}; assert(f_open(&f, name, FA_READ) == FR_OK); assert(f_size(&f) == expected.size());
    std::vector<unsigned char> actual(expected.size() + 1); UINT read = 0;
    assert(f_read(&f, actual.data(), actual.size(), &read) == FR_OK && read == expected.size());
    actual.resize(read); assert(actual == expected); assert(f_close(&f) == FR_OK);
}
static void fat_tests() {
    for (bool enabled : {false, true}) {
        batch = enabled; Flash flash(2 * 1024 * 1024); disk_flash = &flash; disk_wl = mount(flash);
        std::vector<unsigned char> work(4096); MKFS_PARM options{FM_FAT, 2, 0, 0, 4096};
        FATFS fs[2]{};
        for (const char *drive : {"0:", "1:"}) {
            assert(f_mkfs(drive, &options, work.data(), work.size()) == FR_OK);
            assert(f_mount(&fs[drive[0] - '0'], drive, 1) == FR_OK);
        }
        std::vector<unsigned char> canary(12345), data(512 * 1024 + 513), small(4097);
        fill(canary, 100); fill(data, 102); fill(small, 105);
        file_write("0:/canary.bin", canary, 513);
        file_write("0:/large.bin", data, 512 * 1024); file_check("0:/large.bin", data); file_check("0:/canary.bin", canary);
        // Rewrites, unaligned appends and short final sectors.
        file_write("0:/large.bin", small, 511, true);
        auto appended = data; appended.insert(appended.end(), small.begin(), small.end()); file_check("0:/large.bin", appended);
        // Interleave growth of two files to force noncontiguous FAT successors.
        file_write("0:/frag.bin", {}, 1); file_write("0:/other.bin", {}, 1);
        for (int i = 0; i < 16; ++i) {
            std::vector<unsigned char> page(4096, i);
            file_write("0:/frag.bin", page, 4096, true); file_write("0:/other.bin", page, 4096, true);
        }
        std::vector<unsigned char> replacement(65536); fill(replacement, 171);
        FIL f{}; assert(f_open(&f, "0:/frag.bin", FA_WRITE) == FR_OK);
        UINT written = 0; assert(f_write(&f, replacement.data(), replacement.size(), &written) == FR_OK && written == replacement.size());
        assert(f_close(&f) == FR_OK); file_check("0:/frag.bin", replacement); file_check("0:/canary.bin", canary);
        std::vector<unsigned char> other; for (int i = 0; i < 16; ++i) other.insert(other.end(), 4096, i);
        file_check("0:/other.bin", other);
        DWORD free_before = 0, free_after = 0; FATFS *volume;
        assert(f_getfree("0:", &free_before, &volume) == FR_OK);
        std::vector<unsigned char> too_big(3 * 1024 * 1024); fill(too_big, 191);
        assert(f_open(&f, "0:/full.bin", FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
        assert(f_write(&f, too_big.data(), too_big.size(), &written) == FR_OK && written < too_big.size());
        assert(f_close(&f) == FR_OK); too_big.resize(written); file_check("0:/full.bin", too_big);
        file_check("0:/canary.bin", canary); file_check("0:/other.bin", other);
        assert(f_unlink("0:/full.bin") == FR_OK); assert(f_getfree("0:", &free_after, &volume) == FR_OK);
        assert(free_before == free_after);
        file_write("1:/sd.bin", data, 128 * 1024); file_check("1:/sd.bin", data);
        for (int drive = 0; drive < 2; ++drive) assert(f_mount(nullptr, drive ? "1:" : "0:", 0) == FR_OK);
        disk_wl.reset(); disk_wl = mount(flash);
        assert(f_mount(&fs[0], "0:", 1) == FR_OK); file_check("0:/large.bin", appended); file_check("0:/other.bin", other);
        file_check("0:/canary.bin", canary); assert(f_mount(nullptr, "0:", 0) == FR_OK);
        std::printf("FatFs: bulk=%d contiguous/fragmented/append/tail/full/other-drive/remount PASS\n", enabled);
        disk_wl.reset();
    }
}

int main() { mapping_tests(); power_cut_tests(); fat_tests(); std::puts("ALL NOR BATCH HOST TESTS PASSED"); }
