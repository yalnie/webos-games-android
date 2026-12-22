#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <elf.h>
#include <string>
#include <sys/time.h>
#include <unistd.h>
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
constexpr uint32_t kGuestHeapBase = 0x20000000u;
constexpr uint32_t kGuestStackTop = 0xBFFF0000u;
constexpr uint32_t kGuestStackSize = 0x00100000u; /* 1 MiB */
constexpr uint32_t kHleStubBase = 0xF0000000u;
constexpr uint32_t kHleStubStride = 8u; /* SVC #imm; BX LR */
constexpr uint32_t kExitStubIdx = 0x00FFFFFFu;
constexpr uint32_t kArmSvcBase = 0xEF000000u;
constexpr uint32_t kArmBxLr = 0xE12FFF1Eu;

/* ARM ELF relocation types */
constexpr uint32_t kRArmAbs32 = 2;
constexpr uint32_t kRArmCopy = 20;
constexpr uint32_t kRArmGlobDat = 21;
constexpr uint32_t kRArmJumpSlot = 22;
constexpr uint32_t kRArmRelative = 23;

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

    std::string ReadCString(uint32_t addr, size_t max_len = 256) const {
        std::string s;
        s.reserve(32);
        for (size_t i = 0; i < max_len; ++i) {
            uint8_t c = Read8(addr + static_cast<uint32_t>(i));
            if (c == 0) break;
            s.push_back(static_cast<char>(c));
        }
        return s;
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

    uint32_t Alloc(uint32_t size, uint32_t align = 8) {
        if (size == 0) size = 1;
        if (align == 0) align = 1;
        heap_cursor_ = (heap_cursor_ + (align - 1)) & ~(align - 1);
        uint32_t addr = heap_cursor_;
        heap_cursor_ += size;
        return addr;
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
    uint32_t heap_cursor_ = kGuestHeapBase;
};

class HleStubTable {
public:
    HleStubTable(GuestMemory& mem) : mem_(mem) {
        /* Place an exit stub at kHleStubBase for returning from guest main() */
        exit_stub_addr_ = kHleStubBase;
        mem_.Write32(exit_stub_addr_, kArmSvcBase | (kExitStubIdx & 0x00FFFFFFu));
        mem_.Write32(exit_stub_addr_ + 4, kArmBxLr);
        next_idx_ = 1;
    }

    uint32_t GetOrCreate(const std::string& sym_name) {
        auto it = sym_to_addr_.find(sym_name);
        if (it != sym_to_addr_.end()) return it->second;

        uint32_t idx = next_idx_++;
        uint32_t addr = kHleStubBase + idx * kHleStubStride;
        mem_.Write32(addr, kArmSvcBase | (idx & 0x00FFFFFFu));
        mem_.Write32(addr + 4, kArmBxLr);

        sym_to_addr_.emplace(sym_name, addr);
        idx_to_sym_.emplace(idx, sym_name);
        return addr;
    }

    const std::string* LookupByIndex(uint32_t idx) const {
        auto it = idx_to_sym_.find(idx);
        if (it == idx_to_sym_.end()) return nullptr;
        return &it->second;
    }

    uint32_t exit_stub_addr() const { return exit_stub_addr_; }
    size_t count() const { return idx_to_sym_.size(); }

    void DumpImports() const {
        std::string line;
        for (uint32_t i = 1; i < next_idx_; ++i) {
            auto it = idx_to_sym_.find(i);
            if (it == idx_to_sym_.end()) continue;
            if (!line.empty() && line.size() + it->second.size() + 2 > 180) {
                LOGI("HLE imports: %s", line.c_str());
                line.clear();
            }
            if (!line.empty()) line += ", ";
            line += it->second;
        }
        if (!line.empty()) {
            LOGI("HLE imports: %s", line.c_str());
        }
    }

private:
    GuestMemory& mem_;
    uint32_t exit_stub_addr_ = kHleStubBase;
    uint32_t next_idx_ = 1;
    std::unordered_map<std::string, uint32_t> sym_to_addr_;
    std::unordered_map<uint32_t, std::string> idx_to_sym_;
};

class WebOSA32Callbacks final : public Dynarmic::A32::UserCallbacks {
public:
    WebOSA32Callbacks(GuestMemory& mem, HleStubTable& stubs, uint32_t guest_argv, uint32_t guest_argc)
        : mem_(mem), stubs_(stubs), guest_argv_(guest_argv), guest_argc_(guest_argc) {}

    void SetJit(Dynarmic::A32::Jit* jit) { jit_ = jit; }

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
        if (!jit_) {
            halted_ = true;
            return;
        }
        auto& regs = jit_->Regs();
        if (swi == kExitStubIdx) {
            LOGI("Guest main() returned r0=%u (0x%x)", regs[0], regs[0]);
            exit_code_ = static_cast<int>(regs[0]);
            halted_ = true;
            jit_->HaltExecution();
            return;
        }

        const std::string* sym = stubs_.LookupByIndex(swi);
        if (!sym) {
            LOGW("Unknown SVC 0x%x at lr=0x%08x", swi, regs[14]);
            halted_ = true;
            jit_->HaltExecution();
            return;
        }

        LOGI("HLE call: %s(r0=0x%08x, r1=0x%08x, r2=0x%08x, r3=0x%08x) lr=0x%08x",
             sym->c_str(), regs[0], regs[1], regs[2], regs[3], regs[14]);

        if (*sym == "__libc_start_main") {
            /* int __libc_start_main(main, argc, ubp_av, init, fini, rtld_fini, stack_end) */
            uint32_t guest_main = regs[0];
            uint32_t argc = guest_argc_;
            uint32_t argv = guest_argv_;
            LOGI("Entering guest main() at 0x%08x (argc=%u, argv=0x%08x)", guest_main, argc, argv);
            regs[0] = argc;
            regs[1] = argv;
            regs[2] = 0; /* envp */
            regs[14] = stubs_.exit_stub_addr();
            pending_pc_ = guest_main;
            has_pending_pc_ = true;
            jit_->HaltExecution();
            return;
        }

        if (*sym == "__cxa_atexit" || *sym == "__aeabi_atexit" || *sym == "atexit") {
            regs[0] = 0;
            return;
        }

        if (*sym == "malloc" || *sym == "_Znwj" || *sym == "_Znaj") {
            regs[0] = mem_.Alloc(regs[0]);
            return;
        }

        if (*sym == "calloc") {
            uint32_t total = regs[0] * regs[1];
            uint32_t ptr = mem_.Alloc(total);
            mem_.ZeroRange(ptr, total);
            regs[0] = ptr;
            return;
        }

        if (*sym == "free" || *sym == "_ZdlPv" || *sym == "_ZdaPv") {
            return;
        }

        /* GCC C++11 static local guard variables */
        if (*sym == "__cxa_guard_acquire") {
            uint32_t guard_addr = regs[0];
            uint8_t init_done = mem_.Read8(guard_addr);
            regs[0] = init_done ? 0 : 1;
            return;
        }
        if (*sym == "__cxa_guard_release") {
            mem_.Write8(regs[0], 1);
            return;
        }
        if (*sym == "__cxa_guard_abort") {
            return;
        }

        /* GNU libstdc++ COW std::string (_Rep sits 12 bytes before _M_p: {len, cap, refcount}) */
        auto make_gnu_string = [&](uint32_t this_ptr, const std::string& val) {
            uint32_t len = static_cast<uint32_t>(val.size());
            uint32_t cap = len;
            uint32_t rep = mem_.Alloc(12 + len + 1, 4);
            mem_.Write32(rep + 0, len);
            mem_.Write32(rep + 4, cap);
            mem_.Write32(rep + 8, 0); /* refcount */
            uint32_t data = rep + 12;
            if (len > 0) mem_.WriteBuffer(data, val.data(), len);
            mem_.Write8(data + len, 0);
            mem_.Write32(this_ptr, data);
        };
        auto read_gnu_string = [&](uint32_t this_ptr) -> std::string {
            uint32_t data = mem_.Read32(this_ptr);
            if (!data) return {};
            uint32_t len = mem_.Read32(data - 12);
            if (len > 1024 * 1024) return mem_.ReadCString(data, 4096);
            std::string out(len, '\0');
            for (uint32_t i = 0; i < len; ++i) {
                out[i] = static_cast<char>(mem_.Read8(data + i));
            }
            return out;
        };

        if (*sym == "_ZNSsC1EPKcRKSaIcE") {
            std::string s = regs[1] ? mem_.ReadCString(regs[1], 4096) : std::string();
            make_gnu_string(regs[0], s);
            LOGI("  std::string(\"%s\") -> *0x%08x", s.c_str(), regs[0]);
            return;
        }
        if (*sym == "_ZNSsC1ERKSs") {
            make_gnu_string(regs[0], read_gnu_string(regs[1]));
            return;
        }
        if (*sym == "_ZNSsC1Ev") {
            make_gnu_string(regs[0], "");
            return;
        }
        if (*sym == "_ZNSsD1Ev" || *sym == "_ZNSs4_Rep10_M_destroyERKSaIcE" ||
            *sym == "_ZNSs4_Rep10_M_disposeERKSaIcE") {
            return;
        }
        if (*sym == "_ZNSsaSEPKc" || *sym == "_ZNSs6assignEPKc") {
            make_gnu_string(regs[0], regs[1] ? mem_.ReadCString(regs[1], 4096) : std::string());
            return;
        }
        if (*sym == "_ZNSsaSERKSs" || *sym == "_ZNSs6assignERKSs") {
            make_gnu_string(regs[0], read_gnu_string(regs[1]));
            return;
        }
        if (*sym == "_ZNSspLEPKc" || *sym == "_ZNSs6appendEPKc") {
            std::string cur = read_gnu_string(regs[0]);
            if (regs[1]) cur += mem_.ReadCString(regs[1], 4096);
            make_gnu_string(regs[0], cur);
            return;
        }
        if (*sym == "_ZNSspLERKSs" || *sym == "_ZNSs6appendERKSs") {
            std::string cur = read_gnu_string(regs[0]);
            cur += read_gnu_string(regs[1]);
            make_gnu_string(regs[0], cur);
            return;
        }
        if (*sym == "_ZNSs6appendEPKcj") {
            std::string cur = read_gnu_string(regs[0]);
            for (uint32_t i = 0; i < regs[2]; ++i) {
                cur.push_back(static_cast<char>(mem_.Read8(regs[1] + i)));
            }
            make_gnu_string(regs[0], cur);
            return;
        }
        if (*sym == "_ZNSspLEc") {
            std::string cur = read_gnu_string(regs[0]);
            cur.push_back(static_cast<char>(regs[1] & 0xFF));
            make_gnu_string(regs[0], cur);
            return;
        }
        if (*sym == "_ZNSs5clearEv") {
            make_gnu_string(regs[0], "");
            return;
        }
        if (*sym == "_ZNSs7reserveEj") {
            return;
        }
        if (*sym == "_ZNKSs5c_strEv") {
            regs[0] = mem_.Read32(regs[0]);
            return;
        }
        if (*sym == "_ZNKSs4sizeEv" || *sym == "_ZNKSs6lengthEv") {
            uint32_t data = mem_.Read32(regs[0]);
            regs[0] = data ? mem_.Read32(data - 12) : 0;
            return;
        }
        if (*sym == "_ZNKSs5emptyEv") {
            uint32_t data = mem_.Read32(regs[0]);
            regs[0] = (!data || mem_.Read32(data - 12) == 0) ? 1 : 0;
            return;
        }
        if (*sym == "_ZNKSs7compareEPKc") {
            std::string a = read_gnu_string(regs[0]);
            std::string b = regs[1] ? mem_.ReadCString(regs[1], 4096) : std::string();
            regs[0] = static_cast<uint32_t>(std::strcmp(a.c_str(), b.c_str()));
            return;
        }
        if (*sym == "_ZNKSs7compareERKSs") {
            std::string a = read_gnu_string(regs[0]);
            std::string b = read_gnu_string(regs[1]);
            regs[0] = static_cast<uint32_t>(std::strcmp(a.c_str(), b.c_str()));
            return;
        }

        /* Core libc memory / string routines */
        if (*sym == "memcpy" || *sym == "memmove" || *sym == "__aeabi_memcpy" ||
            *sym == "__aeabi_memcpy4" || *sym == "__aeabi_memcpy8" ||
            *sym == "__aeabi_memmove" || *sym == "__aeabi_memmove4") {
            uint32_t dst = regs[0], src = regs[1], n = regs[2];
            std::vector<uint8_t> tmp(n);
            for (uint32_t i = 0; i < n; ++i) tmp[i] = mem_.Read8(src + i);
            for (uint32_t i = 0; i < n; ++i) mem_.Write8(dst + i, tmp[i]);
            return;
        }
        if (*sym == "memset" || *sym == "__aeabi_memset" || *sym == "__aeabi_memset4") {
            uint32_t dst = regs[0], val = regs[1], n = regs[2];
            if (sym->rfind("__aeabi_", 0) == 0) std::swap(val, n);
            for (uint32_t i = 0; i < n; ++i) mem_.Write8(dst + i, static_cast<uint8_t>(val & 0xFF));
            return;
        }
        if (*sym == "__aeabi_memclr" || *sym == "__aeabi_memclr4" || *sym == "__aeabi_memclr8") {
            mem_.ZeroRange(regs[0], regs[1]);
            return;
        }
        if (*sym == "memcmp") {
            uint32_t a = regs[0], b = regs[1], n = regs[2];
            int res = 0;
            for (uint32_t i = 0; i < n; ++i) {
                int da = mem_.Read8(a + i), db = mem_.Read8(b + i);
                if (da != db) { res = da - db; break; }
            }
            regs[0] = static_cast<uint32_t>(res);
            return;
        }
        if (*sym == "strlen") {
            std::string s = mem_.ReadCString(regs[0], 65536);
            regs[0] = static_cast<uint32_t>(s.size());
            return;
        }
        if (*sym == "strcmp") {
            std::string a = mem_.ReadCString(regs[0], 4096);
            std::string b = mem_.ReadCString(regs[1], 4096);
            regs[0] = static_cast<uint32_t>(std::strcmp(a.c_str(), b.c_str()));
            return;
        }
        if (*sym == "strncmp") {
            std::string a = mem_.ReadCString(regs[0], regs[2]);
            std::string b = mem_.ReadCString(regs[1], regs[2]);
            regs[0] = static_cast<uint32_t>(std::strncmp(a.c_str(), b.c_str(), regs[2]));
            return;
        }
        if (*sym == "strcpy") {
            std::string s = mem_.ReadCString(regs[1], 65536);
            mem_.WriteBuffer(regs[0], s.c_str(), s.size() + 1);
            return;
        }
        if (*sym == "strncpy") {
            uint32_t dst = regs[0], src = regs[1], n = regs[2];
            bool ended = false;
            for (uint32_t i = 0; i < n; ++i) {
                uint8_t c = ended ? 0 : mem_.Read8(src + i);
                if (c == 0) ended = true;
                mem_.Write8(dst + i, c);
            }
            return;
        }
        if (*sym == "strchr") {
            uint32_t p = regs[0];
            uint8_t target = static_cast<uint8_t>(regs[1] & 0xFF);
            for (uint32_t i = 0; i < 65536; ++i) {
                uint8_t c = mem_.Read8(p + i);
                if (c == target) { regs[0] = p + i; return; }
                if (c == 0) break;
            }
            regs[0] = 0;
            return;
        }
        if (*sym == "strstr") {
            std::string hay = mem_.ReadCString(regs[0], 65536);
            std::string needle = mem_.ReadCString(regs[1], 4096);
            size_t pos = hay.find(needle);
            regs[0] = (pos == std::string::npos) ? 0 : (regs[0] + static_cast<uint32_t>(pos));
            return;
        }

        if (*sym == "getenv") {
            regs[0] = 0;
            return;
        }
        if (*sym == "time") {
            time_t t = time(nullptr);
            if (regs[0]) mem_.Write32(regs[0], static_cast<uint32_t>(t));
            regs[0] = static_cast<uint32_t>(t);
            return;
        }
        if (*sym == "gettimeofday") {
            struct timeval tv{};
            gettimeofday(&tv, nullptr);
            if (regs[0]) {
                mem_.Write32(regs[0] + 0, static_cast<uint32_t>(tv.tv_sec));
                mem_.Write32(regs[0] + 4, static_cast<uint32_t>(tv.tv_usec));
            }
            regs[0] = 0;
            return;
        }
        if (*sym == "srand") { srand(regs[0]); return; }
        if (*sym == "rand") { regs[0] = static_cast<uint32_t>(rand()); return; }

        if (*sym == "puts") {
            std::string s = mem_.ReadCString(regs[0], 512);
            LOGI("[guest stdout] %s", s.c_str());
            regs[0] = static_cast<uint32_t>(s.size() + 1);
            return;
        }

        if (*sym == "exit" || *sym == "_exit" || *sym == "abort") {
            LOGI("Guest called %s(%u)", sym->c_str(), regs[0]);
            exit_code_ = static_cast<int>(regs[0]);
            halted_ = true;
            jit_->HaltExecution();
            return;
        }

        LOGW("Unhandled HLE import '%s' - halting emulation (r0..r3 logged above)", sym->c_str());
        halted_ = true;
        jit_->HaltExecution();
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

    bool halted() const { return halted_; }
    int exit_code() const { return exit_code_; }
    bool ConsumePendingPc(uint32_t& pc_out) {
        if (!has_pending_pc_) return false;
        pc_out = pending_pc_;
        has_pending_pc_ = false;
        return true;
    }
    void ResetSlice(uint64_t budget) { ticks_left_ = budget; }

private:
    GuestMemory& mem_;
    HleStubTable& stubs_;
    Dynarmic::A32::Jit* jit_ = nullptr;
    uint32_t guest_argv_ = 0;
    uint32_t guest_argc_ = 0;
    uint64_t ticks_left_ = 1000000;
    uint64_t total_ticks_ = 0;
    uint32_t pending_pc_ = 0;
    bool has_pending_pc_ = false;
    bool halted_ = false;
    int exit_code_ = 0;
};

void ApplyRelTable(GuestMemory& mem, HleStubTable& stubs, uint32_t load_bias,
                   uint32_t rel_addr, uint32_t rel_size, uint32_t rel_ent,
                   uint32_t symtab_addr, uint32_t strtab_addr,
                   const char* label) {
    if (!rel_addr || !rel_size || !rel_ent) return;
    uint32_t count = rel_size / rel_ent;
    uint32_t patched_rel = 0;
    uint32_t patched_hle = 0;
    uint32_t patched_def = 0;

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t entry_addr = rel_addr + i * rel_ent;
        uint32_t r_offset = mem.Read32(entry_addr);
        uint32_t r_info = mem.Read32(entry_addr + 4);
        uint32_t r_type = r_info & 0xFFu;
        uint32_t r_sym = r_info >> 8;
        uint32_t target = r_offset + load_bias;

        if (r_type == kRArmRelative) {
            uint32_t cur = mem.Read32(target);
            mem.Write32(target, cur + load_bias);
            ++patched_rel;
            continue;
        }

        if (r_type == kRArmGlobDat || r_type == kRArmJumpSlot || r_type == kRArmAbs32 || r_type == kRArmCopy) {
            if (r_sym == 0 || !symtab_addr || !strtab_addr) continue;
            uint32_t sym_off = symtab_addr + r_sym * sizeof(Elf32_Sym);
            uint32_t st_name = mem.Read32(sym_off);
            uint32_t st_value = mem.Read32(sym_off + 4);
            uint16_t st_shndx = mem.Read16(sym_off + 14);
            std::string name = mem.ReadCString(strtab_addr + st_name);

            if (st_shndx != SHN_UNDEF && st_value != 0) {
                uint32_t resolved = st_value + load_bias;
                if (r_type == kRArmAbs32) {
                    mem.Write32(target, mem.Read32(target) + resolved);
                } else {
                    mem.Write32(target, resolved);
                }
                ++patched_def;
            } else if (!name.empty()) {
                uint32_t stub = stubs.GetOrCreate(name);
                if (r_type != kRArmCopy) {
                    mem.Write32(target, stub);
                }
                ++patched_hle;
            }
        }
    }

    LOGI("Relocations [%s]: total=%u relative=%u defined=%u hle_stubs=%u",
         label, count, patched_rel, patched_def, patched_hle);
}

bool LoadArm32Elf(const char* elf_path, GuestMemory& mem, HleStubTable& stubs, uint32_t& entry_out) {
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

    uint32_t load_bias = (ehdr.e_type == ET_DYN) ? 0x00400000u : 0u;
    uint32_t dyn_vaddr = 0;
    uint32_t dyn_memsz = 0;

    for (const auto& ph : phdrs) {
        if (ph.p_type == PT_DYNAMIC) {
            dyn_vaddr = ph.p_vaddr + load_bias;
            dyn_memsz = ph.p_memsz;
            continue;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        std::vector<uint8_t> buf(ph.p_filesz);
        if (ph.p_filesz > 0) {
            if (fseek(f, ph.p_offset, SEEK_SET) != 0 ||
                fread(buf.data(), 1, ph.p_filesz, f) != ph.p_filesz) {
                fclose(f);
                LOGE("Failed to read PT_LOAD segment at vaddr=0x%08x", ph.p_vaddr);
                return false;
            }
            mem.WriteBuffer(ph.p_vaddr + load_bias, buf.data(), ph.p_filesz);
        }
        if (ph.p_memsz > ph.p_filesz) {
            mem.ZeroRange(ph.p_vaddr + load_bias + ph.p_filesz, ph.p_memsz - ph.p_filesz);
        }
        LOGI("Mapped guest PT_LOAD: vaddr=0x%08x filesz=0x%x memsz=0x%x",
             ph.p_vaddr + load_bias, ph.p_filesz, ph.p_memsz);
    }

    fclose(f);

    if (dyn_vaddr && dyn_memsz >= sizeof(Elf32_Dyn)) {
        uint32_t symtab = 0, strtab = 0;
        uint32_t rel = 0, relsz = 0, relent = sizeof(Elf32_Rel);
        uint32_t jmprel = 0, pltrelsz = 0;

        for (uint32_t off = 0; off + sizeof(Elf32_Dyn) <= dyn_memsz; off += sizeof(Elf32_Dyn)) {
            int32_t tag = static_cast<int32_t>(mem.Read32(dyn_vaddr + off));
            uint32_t val = mem.Read32(dyn_vaddr + off + 4);
            if (tag == DT_NULL) break;
            switch (tag) {
                case DT_SYMTAB: symtab = val + load_bias; break;
                case DT_STRTAB: strtab = val + load_bias; break;
                case DT_REL: rel = val + load_bias; break;
                case DT_RELSZ: relsz = val; break;
                case DT_RELENT: if (val) relent = val; break;
                case DT_JMPREL: jmprel = val + load_bias; break;
                case DT_PLTRELSZ: pltrelsz = val; break;
                default: break;
            }
        }

        LOGI("PT_DYNAMIC: symtab=0x%08x strtab=0x%08x rel=0x%08x(0x%x) jmprel=0x%08x(0x%x)",
             symtab, strtab, rel, relsz, jmprel, pltrelsz);
        ApplyRelTable(mem, stubs, load_bias, rel, relsz, relent, symtab, strtab, "DT_REL");
        ApplyRelTable(mem, stubs, load_bias, jmprel, pltrelsz, relent, symtab, strtab, "DT_JMPREL");
        LOGI("Total HLE stubs allocated: %zu", stubs.count());
        stubs.DumpImports();
    }

    entry_out = ehdr.e_entry + load_bias;
    return true;
}

} /* namespace */

extern "C" int emu_run_arm32_elf(const char* elf_path) {
    if (!elf_path || !*elf_path) return 1;

    GuestMemory mem;
    HleStubTable stubs(mem);
    uint32_t entry = 0;
    if (!LoadArm32Elf(elf_path, mem, stubs, entry)) {
        return 1;
    }

    mem.ZeroRange(kGuestStackTop - kGuestStackSize, kGuestStackSize);

    /* Build guest argv = { elf_path, NULL } */
    uint32_t arg0_addr = mem.Alloc(static_cast<uint32_t>(std::strlen(elf_path) + 1));
    mem.WriteBuffer(arg0_addr, elf_path, std::strlen(elf_path) + 1);
    uint32_t argv_addr = mem.Alloc(8, 4);
    mem.Write32(argv_addr, arg0_addr);
    mem.Write32(argv_addr + 4, 0);

    /* Push argc/argv/envp/auxv onto initial stack for _start */
    uint32_t sp = kGuestStackTop - 32;
    mem.Write32(sp + 0, 1);         /* argc = 1 */
    mem.Write32(sp + 4, arg0_addr); /* argv[0] */
    mem.Write32(sp + 8, 0);         /* argv[1] = NULL */
    mem.Write32(sp + 12, 0);        /* envp[0] = NULL */

    WebOSA32Callbacks cb(mem, stubs, argv_addr, 1);
    Dynarmic::ExclusiveMonitor monitor(1);
    Dynarmic::A32::UserConfig config;
    config.callbacks = &cb;
    config.global_monitor = &monitor;
    config.processor_id = 0;
    config.arch_version = Dynarmic::A32::ArchVersion::v7;

    Dynarmic::A32::Jit jit(config);
    cb.SetJit(&jit);

    jit.Regs()[13] = sp;
    jit.Regs()[14] = stubs.exit_stub_addr();
    jit.Regs()[15] = entry & ~1u;
    if (entry & 1u) {
        jit.SetCpsr(jit.Cpsr() | (1u << 5)); /* Thumb bit */
    }

    LOGI("dynarmic A32 JIT initialized for %s (entry=0x%08x, sp=0x%08x)",
         elf_path, entry, sp);

    for (int slice = 0; slice < 64 && !cb.halted(); ++slice) {
        cb.ResetSlice(2000000);
        jit.Run();

        uint32_t next_pc = 0;
        if (cb.ConsumePendingPc(next_pc)) {
            jit.Regs()[15] = next_pc & ~1u;
            uint32_t cpsr = jit.Cpsr();
            if (next_pc & 1u) cpsr |= (1u << 5);
            else cpsr &= ~(1u << 5);
            jit.SetCpsr(cpsr);
            continue;
        }

        if (jit.Regs()[15] == 0) {
            LOGE("Guest jumped to NULL (pc=0x00000000, lr=0x%08x)", jit.Regs()[14]);
            break;
        }
    }

    LOGI("dynarmic A32 JIT stopped at pc=0x%08x (halted=%d, exit_code=%d)",
         jit.Regs()[15], cb.halted() ? 1 : 0, cb.exit_code());
    return cb.exit_code();
}
