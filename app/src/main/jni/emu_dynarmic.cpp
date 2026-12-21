#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <elf.h>
#include <unordered_map>
#include <vector>

#include <android/log.h>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/exclusive_monitor.h>

#define TAG "WebOSEmu"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

constexpr uint32_t kPageSize = 4096;
constexpr uint32_t kPageMask = kPageSize - 1;
constexpr uint32_t kGuestStackTop = 0xBFFF0000u;
constexpr uint32_t kGuestStackSize = 0x00100000u; /* 1 MiB */

class GuestMemory {
public:
    uint8_t Read8(uint32_t addr) const {
        auto it = pages_.find(addr & ~kPageMask);
        if (it == pages_.end()) return 0;
        return it->second[addr & kPageMask];
    }

    void Write8(uint32_t addr, uint8_t val) {
        auto& page = EnsurePage(addr & ~kPageMask);
        page[addr & kPageMask] = val;
    }

    void WriteBuffer(uint32_t addr, const void* src, size_t len) {
        const auto* bytes = static_cast<const uint8_t*>(src);
        for (size_t i = 0; i < len; ++i) {
            Write8(addr + static_cast<uint32_t>(i), bytes[i]);
        }
    }

    void ZeroRange(uint32_t addr, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            Write8(addr + static_cast<uint32_t>(i), 0);
        }
    }

    uint16_t Read16(uint32_t addr) const {
        uint16_t v = 0;
        v |= static_cast<uint16_t>(Read8(addr));
        v |= static_cast<uint16_t>(Read8(addr + 1)) << 8;
        return v;
    }

    uint32_t Read32(uint32_t addr) const {
        uint32_t v = 0;
        v |= static_cast<uint32_t>(Read8(addr));
        v |= static_cast<uint32_t>(Read8(addr + 1)) << 8;
        v |= static_cast<uint32_t>(Read8(addr + 2)) << 16;
        v |= static_cast<uint32_t>(Read8(addr + 3)) << 24;
        return v;
    }

    uint64_t Read64(uint32_t addr) const {
        return static_cast<uint64_t>(Read32(addr)) |
               (static_cast<uint64_t>(Read32(addr + 4)) << 32);
    }

    void Write16(uint32_t addr, uint16_t val) {
        Write8(addr, static_cast<uint8_t>(val & 0xFF));
        Write8(addr + 1, static_cast<uint8_t>((val >> 8) & 0xFF));
    }

    void Write32(uint32_t addr, uint32_t val) {
        Write8(addr, static_cast<uint8_t>(val & 0xFF));
        Write8(addr + 1, static_cast<uint8_t>((val >> 8) & 0xFF));
        Write8(addr + 2, static_cast<uint8_t>((val >> 16) & 0xFF));
        Write8(addr + 3, static_cast<uint8_t>((val >> 24) & 0xFF));
    }

    void Write64(uint32_t addr, uint64_t val) {
        Write32(addr, static_cast<uint32_t>(val & 0xFFFFFFFFu));
        Write32(addr + 4, static_cast<uint32_t>(val >> 32));
    }

private:
    std::array<uint8_t, kPageSize>& EnsurePage(uint32_t page_base) {
        auto it = pages_.find(page_base);
        if (it == pages_.end()) {
            it = pages_.emplace(page_base, std::array<uint8_t, kPageSize>{}).first;
        }
        return it->second;
    }

    std::unordered_map<uint32_t, std::array<uint8_t, kPageSize>> pages_;
};

class WebOSA32Callbacks final : public Dynarmic::A32::UserCallbacks {
public:
    explicit WebOSA32Callbacks(GuestMemory& mem) : mem_(mem) {}

    uint8_t MemoryRead8(uint32_t vaddr) override { return mem_.Read8(vaddr); }
    uint16_t MemoryRead16(uint32_t vaddr) override { return mem_.Read16(vaddr); }
    uint32_t MemoryRead32(uint32_t vaddr) override { return mem_.Read32(vaddr); }
    uint64_t MemoryRead64(uint32_t vaddr) override { return mem_.Read64(vaddr); }

    void MemoryWrite8(uint32_t vaddr, uint8_t value) override { mem_.Write8(vaddr, value); }
    void MemoryWrite16(uint32_t vaddr, uint16_t value) override { mem_.Write16(vaddr, value); }
    void MemoryWrite32(uint32_t vaddr, uint32_t value) override { mem_.Write32(vaddr, value); }
    void MemoryWrite64(uint32_t vaddr, uint64_t value) override { mem_.Write64(vaddr, value); }

    void InterpreterFallback(uint32_t pc, size_t num_instructions) override {
        LOGW("InterpreterFallback at pc=0x%08x (n=%zu)", pc, num_instructions);
        halted_ = true;
    }

    void CallSVC(uint32_t swi) override {
        LOGI("CallSVC(0x%x) - HLE trampoline table not wired yet", swi);
        halted_ = true;
    }

    void ExceptionRaised(uint32_t pc, Dynarmic::A32::Exception exception) override {
        LOGE("ExceptionRaised at pc=0x%08x exc=%d", pc, static_cast<int>(exception));
        halted_ = true;
    }

    void AddTicks(uint64_t ticks) override {
        if (ticks > ticks_left_) {
            ticks_left_ = 0;
        } else {
            ticks_left_ -= ticks;
        }
        total_ticks_ += ticks;
    }

    uint64_t GetTicksRemaining() override { return halted_ ? 0 : ticks_left_; }

    uint64_t GetCNTPCT() override { return total_ticks_; }

    bool halted() const { return halted_; }
    void ResetSlice(uint64_t budget) { ticks_left_ = budget; }

private:
    GuestMemory& mem_;
    uint64_t ticks_left_ = 1000000;
    uint64_t total_ticks_ = 0;
    bool halted_ = false;
};

bool LoadArm32Elf(const char* elf_path, GuestMemory& mem, uint32_t& entry_out) {
    FILE* f = fopen(elf_path, "rb");
    if (!f) {
        LOGE("Failed to open ELF: %s", elf_path);
        return false;
    }

    Elf32_Ehdr ehdr{};
    if (fread(&ehdr, 1, sizeof(ehdr), f) != sizeof(ehdr)) {
        fclose(f);
        LOGE("Failed to read ELF header: %s", elf_path);
        return false;
    }

    if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS32 ||
        ehdr.e_machine != EM_ARM) {
        fclose(f);
        LOGE("Not a 32-bit ARM ELF: %s", elf_path);
        return false;
    }

    std::vector<Elf32_Phdr> phdrs(ehdr.e_phnum);
    if (fseek(f, ehdr.e_phoff, SEEK_SET) != 0 ||
        fread(phdrs.data(), sizeof(Elf32_Phdr), ehdr.e_phnum, f) != ehdr.e_phnum) {
        fclose(f);
        LOGE("Failed to read program headers: %s", elf_path);
        return false;
    }

    for (const auto& ph : phdrs) {
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        std::vector<uint8_t> buf(ph.p_filesz);
        if (ph.p_filesz > 0) {
            if (fseek(f, ph.p_offset, SEEK_SET) != 0 ||
                fread(buf.data(), 1, ph.p_filesz, f) != ph.p_filesz) {
                fclose(f);
                LOGE("Failed to read PT_LOAD segment at vaddr=0x%08x", ph.p_vaddr);
                return false;
            }
            mem.WriteBuffer(ph.p_vaddr, buf.data(), ph.p_filesz);
        }
        if (ph.p_memsz > ph.p_filesz) {
            mem.ZeroRange(ph.p_vaddr + ph.p_filesz, ph.p_memsz - ph.p_filesz);
        }
        LOGI("Mapped guest PT_LOAD: vaddr=0x%08x filesz=0x%x memsz=0x%x",
             ph.p_vaddr, ph.p_filesz, ph.p_memsz);
    }

    fclose(f);
    entry_out = ehdr.e_entry;
    return true;
}

} /* namespace */

extern "C" int emu_run_arm32_elf(const char* elf_path) {
    if (!elf_path || !*elf_path) return 1;

    GuestMemory mem;
    uint32_t entry = 0;
    if (!LoadArm32Elf(elf_path, mem, entry)) {
        return 1;
    }

    mem.ZeroRange(kGuestStackTop - kGuestStackSize, kGuestStackSize);

    WebOSA32Callbacks cb(mem);
    Dynarmic::ExclusiveMonitor monitor(1);
    Dynarmic::A32::UserConfig config;
    config.callbacks = &cb;
    config.global_monitor = &monitor;
    config.processor_id = 0;
    config.arch_version = Dynarmic::A32::ArchVersion::v7;

    Dynarmic::A32::Jit jit(config);
    jit.Regs()[13] = kGuestStackTop - 16; /* SP */
    jit.Regs()[15] = entry & ~1u;         /* PC */
    if (entry & 1u) {
        jit.SetCpsr(jit.Cpsr() | (1u << 5)); /* Thumb bit */
    }

    LOGI("dynarmic A32 JIT initialized for %s (entry=0x%08x, sp=0x%08x)",
         elf_path, entry, jit.Regs()[13]);

    cb.ResetSlice(1000000);
    jit.Run();
    LOGI("dynarmic A32 JIT stopped at pc=0x%08x (halted=%d)", jit.Regs()[15], cb.halted() ? 1 : 0);
    return 0;
}
