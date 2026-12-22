#include <algorithm>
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
#include <fcntl.h>
#include <string>
#include <sys/time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include <GLES2/gl2.h>
#include <android/log.h>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/exclusive_monitor.h>

#include "SDL.h"
#include "webos_bridge.h"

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

constexpr uint32_t kRArmAbs32 = 2;
constexpr uint32_t kRArmCopy = 20;
constexpr uint32_t kRArmGlobDat = 21;
constexpr uint32_t kRArmJumpSlot = 22;
constexpr uint32_t kRArmRelative = 23;

/* IEEE-754 bit conversion helpers */
inline float U32ToF32(uint32_t v) { float f; std::memcpy(&f, &v, 4); return f; }
inline uint32_t F32ToU32(float f) { uint32_t v; std::memcpy(&v, &f, 4); return v; }
inline double U64ToF64(uint64_t v) { double d; std::memcpy(&d, &v, 8); return d; }
inline uint64_t F64ToU64(double d) { uint64_t v; std::memcpy(&v, &d, 8); return v; }
inline uint64_t PairToU64(uint32_t lo, uint32_t hi) { return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32); }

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

    void ReadBuffer(uint32_t addr, void* dst, size_t len) const {
        auto* out = static_cast<uint8_t*>(dst);
        for (size_t i = 0; i < len; ++i) {
            out[i] = Read8(addr + static_cast<uint32_t>(i));
        }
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
        return static_cast<uint16_t>(Read8(addr)) | (static_cast<uint16_t>(Read8(addr + 1)) << 8);
    }

    uint32_t Read32(uint32_t addr) const {
        return static_cast<uint32_t>(Read8(addr)) |
               (static_cast<uint32_t>(Read8(addr + 1)) << 8) |
               (static_cast<uint32_t>(Read8(addr + 2)) << 16) |
               (static_cast<uint32_t>(Read8(addr + 3)) << 24);
    }

    uint64_t Read64(uint32_t addr) const {
        return static_cast<uint64_t>(Read32(addr)) | (static_cast<uint64_t>(Read32(addr + 4)) << 32);
    }

    std::string ReadCString(uint32_t addr, size_t max_len = 4096) const {
        if (!addr) return {};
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

    uint32_t MakeCString(const std::string& s) {
        uint32_t addr = Alloc(static_cast<uint32_t>(s.size() + 1), 1);
        WriteBuffer(addr, s.c_str(), s.size() + 1);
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

/* GNU libstdc++ 32-bit _Rb_tree_node_base layout:
 * +0x00: color (0 = red, 1 = black)
 * +0x04: parent
 * +0x08: left
 * +0x0C: right
 */
namespace RbTree {
constexpr uint32_t kRed = 0;
constexpr uint32_t kBlack = 1;
constexpr uint32_t kOffColor = 0;
constexpr uint32_t kOffParent = 4;
constexpr uint32_t kOffLeft = 8;
constexpr uint32_t kOffRight = 12;

inline uint32_t Color(GuestMemory& m, uint32_t n) { return m.Read32(n + kOffColor); }
inline void SetColor(GuestMemory& m, uint32_t n, uint32_t c) { m.Write32(n + kOffColor, c); }
inline uint32_t Parent(GuestMemory& m, uint32_t n) { return m.Read32(n + kOffParent); }
inline void SetParent(GuestMemory& m, uint32_t n, uint32_t p) { m.Write32(n + kOffParent, p); }
inline uint32_t Left(GuestMemory& m, uint32_t n) { return m.Read32(n + kOffLeft); }
inline void SetLeft(GuestMemory& m, uint32_t n, uint32_t l) { m.Write32(n + kOffLeft, l); }
inline uint32_t Right(GuestMemory& m, uint32_t n) { return m.Read32(n + kOffRight); }
inline void SetRight(GuestMemory& m, uint32_t n, uint32_t r) { m.Write32(n + kOffRight, r); }

void RotateLeft(GuestMemory& m, uint32_t x, uint32_t& root) {
    uint32_t y = Right(m, x);
    SetRight(m, x, Left(m, y));
    if (Left(m, y) != 0) SetParent(m, Left(m, y), x);
    SetParent(m, y, Parent(m, x));
    if (x == root) root = y;
    else if (x == Left(m, Parent(m, x))) SetLeft(m, Parent(m, x), y);
    else SetRight(m, Parent(m, x), y);
    SetLeft(m, y, x);
    SetParent(m, x, y);
}

void RotateRight(GuestMemory& m, uint32_t x, uint32_t& root) {
    uint32_t y = Left(m, x);
    SetLeft(m, x, Right(m, y));
    if (Right(m, y) != 0) SetParent(m, Right(m, y), x);
    SetParent(m, y, Parent(m, x));
    if (x == root) root = y;
    else if (x == Right(m, Parent(m, x))) SetRight(m, Parent(m, x), y);
    else SetLeft(m, Parent(m, x), y);
    SetRight(m, y, x);
    SetParent(m, x, y);
}

void InsertAndRebalance(GuestMemory& m, bool insert_left, uint32_t x, uint32_t p, uint32_t header) {
    uint32_t root = Parent(m, header);
    SetParent(m, x, p);
    SetLeft(m, x, 0);
    SetRight(m, x, 0);
    SetColor(m, x, kRed);

    if (insert_left) {
        SetLeft(m, p, x);
        if (p == header) {
            SetParent(m, header, x);
            SetRight(m, header, x);
            root = x;
        } else if (p == Left(m, header)) {
            SetLeft(m, header, x);
        }
    } else {
        SetRight(m, p, x);
        if (p == Right(m, header)) SetRight(m, header, x);
    }

    while (x != root && Color(m, Parent(m, x)) == kRed) {
        uint32_t xp = Parent(m, x);
        uint32_t xpp = Parent(m, xp);
        if (xp == Left(m, xpp)) {
            uint32_t y = Right(m, xpp);
            if (y && Color(m, y) == kRed) {
                SetColor(m, xp, kBlack);
                SetColor(m, y, kBlack);
                SetColor(m, xpp, kRed);
                x = xpp;
            } else {
                if (x == Right(m, xp)) {
                    x = xp;
                    RotateLeft(m, x, root);
                    xp = Parent(m, x);
                    xpp = Parent(m, xp);
                }
                SetColor(m, xp, kBlack);
                SetColor(m, xpp, kRed);
                RotateRight(m, xpp, root);
            }
        } else {
            uint32_t y = Left(m, xpp);
            if (y && Color(m, y) == kRed) {
                SetColor(m, xp, kBlack);
                SetColor(m, y, kBlack);
                SetColor(m, xpp, kRed);
                x = xpp;
            } else {
                if (x == Left(m, xp)) {
                    x = xp;
                    RotateRight(m, x, root);
                    xp = Parent(m, x);
                    xpp = Parent(m, xp);
                }
                SetColor(m, xp, kBlack);
                SetColor(m, xpp, kRed);
                RotateLeft(m, xpp, root);
            }
        }
    }
    SetColor(m, root, kBlack);
    SetParent(m, header, root);
}

uint32_t Increment(GuestMemory& m, uint32_t x) {
    if (Right(m, x) != 0) {
        x = Right(m, x);
        while (Left(m, x) != 0) x = Left(m, x);
    } else {
        uint32_t y = Parent(m, x);
        while (x == Right(m, y)) {
            x = y;
            y = Parent(m, y);
        }
        if (Right(m, x) != y) x = y;
    }
    return x;
}

uint32_t Decrement(GuestMemory& m, uint32_t x) {
    if (Color(m, x) == kRed && Parent(m, Parent(m, x)) == x) {
        return Right(m, x);
    }
    if (Left(m, x) != 0) {
        uint32_t y = Left(m, x);
        while (Right(m, y) != 0) y = Right(m, y);
        return y;
    }
    uint32_t y = Parent(m, x);
    while (x == Left(m, y)) {
        x = y;
        y = Parent(m, y);
    }
    return y;
}
} /* namespace RbTree */

class HleStubTable {
public:
    explicit HleStubTable(GuestMemory& mem) : mem_(mem) {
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

private:
    GuestMemory& mem_;
    uint32_t exit_stub_addr_ = kHleStubBase;
    uint32_t next_idx_ = 1;
    std::unordered_map<std::string, uint32_t> sym_to_addr_;
    std::unordered_map<uint32_t, std::string> idx_to_sym_;
};

struct GuestAttribArray {
    bool enabled = false;
    GLint size = 4;
    GLenum type = GL_FLOAT;
    GLboolean normalized = GL_FALSE;
    GLsizei stride = 0;
    uint32_t guest_ptr = 0;
};

static size_t GlTypeSize(GLenum type) {
    switch (type) {
        case GL_BYTE:
        case GL_UNSIGNED_BYTE: return 1;
        case GL_SHORT:
        case GL_UNSIGNED_SHORT: return 2;
        case GL_FLOAT:
        case GL_FIXED: return 4;
        default: return 4;
    }
}

static size_t GlTexBytesPerPixel(GLenum format, GLenum type) {
    if (type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1 || type == GL_UNSIGNED_SHORT_5_6_5) {
        return 2;
    }
    switch (format) {
        case GL_ALPHA:
        case GL_LUMINANCE: return 1;
        case GL_LUMINANCE_ALPHA: return 2;
        case GL_RGB: return 3;
        case GL_RGBA: return 4;
        default: return 4;
    }
}

class WebOSA32Callbacks final : public Dynarmic::A32::UserCallbacks {
public:
    WebOSA32Callbacks(GuestMemory& mem, HleStubTable& stubs, uint32_t guest_argv, uint32_t guest_argc)
        : mem_(mem), stubs_(stubs), guest_argv_(guest_argv), guest_argc_(guest_argc) {
        guest_errno_addr_ = mem_.Alloc(4, 4);
        mem_.Write32(guest_errno_addr_, 0);
    }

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

    void ExceptionRaised(uint32_t pc, Dynarmic::A32::Exception exception) override {
        LOGE("ExceptionRaised at pc=0x%08x exc=%d", pc, static_cast<int>(exception));
        halted_ = true;
    }

    void AddTicks(uint64_t ticks) override {
        if (ticks > ticks_left_) ticks_left_ = 0;
        else ticks_left_ -= ticks;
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

    void CallSVC(uint32_t swi) override {
        if (!jit_) { halted_ = true; return; }
        auto& regs = jit_->Regs();

        if (swi == kExitStubIdx) {
            LOGI("Guest main() returned r0=%u (0x%x)", regs[0], regs[0]);
            exit_code_ = static_cast<int>(regs[0]);
            halted_ = true;
            jit_->HaltExecution();
            return;
        }

        const std::string* sym_ptr = stubs_.LookupByIndex(swi);
        if (!sym_ptr) {
            LOGW("Unknown SVC 0x%x at lr=0x%08x", swi, regs[14]);
            halted_ = true;
            jit_->HaltExecution();
            return;
        }
        const std::string& sym = *sym_ptr;

        auto stack_arg = [&](uint32_t index) -> uint32_t {
            return mem_.Read32(regs[13] + index * 4);
        };

        auto make_gnu_string = [&](uint32_t this_ptr, const std::string& val) {
            uint32_t len = static_cast<uint32_t>(val.size());
            uint32_t rep = mem_.Alloc(12 + len + 1, 4);
            mem_.Write32(rep + 0, len);
            mem_.Write32(rep + 4, len);
            mem_.Write32(rep + 8, 0);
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
            for (uint32_t i = 0; i < len; ++i) out[i] = static_cast<char>(mem_.Read8(data + i));
            return out;
        };

        /* -------- Startup & runtime -------- */
        if (sym == "__libc_start_main") {
            uint32_t guest_main = regs[0];
            LOGI("Entering guest main() at 0x%08x (argc=%u, argv=0x%08x)", guest_main, guest_argc_, guest_argv_);
            regs[0] = guest_argc_;
            regs[1] = guest_argv_;
            regs[2] = 0;
            regs[14] = stubs_.exit_stub_addr();
            pending_pc_ = guest_main;
            has_pending_pc_ = true;
            jit_->HaltExecution();
            return;
        }
        if (sym == "__cxa_atexit" || sym == "__aeabi_atexit" || sym == "atexit" ||
            sym == "__gmon_start__" || sym == "_ZNSt8ios_base4InitC1Ev" ||
            sym == "_ZNSt8ios_base4InitD1Ev" || sym == "__cxa_guard_abort") {
            regs[0] = 0;
            return;
        }
        if (sym == "__cxa_guard_acquire") {
            regs[0] = mem_.Read8(regs[0]) ? 0 : 1;
            return;
        }
        if (sym == "__cxa_guard_release") {
            mem_.Write8(regs[0], 1);
            return;
        }
        if (sym == "__errno_location") {
            regs[0] = guest_errno_addr_;
            return;
        }
        if (sym == "exit" || sym == "_exit" || sym == "abort" || sym == "__cxa_pure_virtual") {
            LOGI("Guest called %s(%u) lr=0x%08x", sym.c_str(), regs[0], regs[14]);
            exit_code_ = static_cast<int>(regs[0]);
            halted_ = true;
            jit_->HaltExecution();
            return;
        }

        /* -------- Allocators -------- */
        if (sym == "malloc" || sym == "_Znwj" || sym == "_Znaj") {
            regs[0] = mem_.Alloc(regs[0]);
            return;
        }
        if (sym == "calloc") {
            uint32_t total = regs[0] * regs[1];
            uint32_t ptr = mem_.Alloc(total);
            mem_.ZeroRange(ptr, total);
            regs[0] = ptr;
            return;
        }
        if (sym == "free" || sym == "_ZdlPv" || sym == "_ZdaPv") {
            return;
        }

        /* -------- ARM EABI integer / soft-float helpers -------- */
        if (sym == "__aeabi_idiv") {
            int32_t a = static_cast<int32_t>(regs[0]), b = static_cast<int32_t>(regs[1]);
            regs[0] = b ? static_cast<uint32_t>(a / b) : 0;
            return;
        }
        if (sym == "__aeabi_uidiv") {
            regs[0] = regs[1] ? (regs[0] / regs[1]) : 0;
            return;
        }
        if (sym == "__aeabi_idivmod") {
            int32_t a = static_cast<int32_t>(regs[0]), b = static_cast<int32_t>(regs[1]);
            regs[0] = b ? static_cast<uint32_t>(a / b) : 0;
            regs[1] = b ? static_cast<uint32_t>(a % b) : 0;
            return;
        }
        if (sym == "__aeabi_uidivmod") {
            uint32_t a = regs[0], b = regs[1];
            regs[0] = b ? (a / b) : 0;
            regs[1] = b ? (a % b) : 0;
            return;
        }
        if (sym == "__aeabi_uldivmod") {
            uint64_t a = PairToU64(regs[0], regs[1]);
            uint64_t b = PairToU64(regs[2], regs[3]);
            uint64_t q = b ? (a / b) : 0;
            uint64_t r = b ? (a % b) : 0;
            regs[0] = static_cast<uint32_t>(q);
            regs[1] = static_cast<uint32_t>(q >> 32);
            regs[2] = static_cast<uint32_t>(r);
            regs[3] = static_cast<uint32_t>(r >> 32);
            return;
        }
        if (sym == "__aeabi_fadd") { regs[0] = F32ToU32(U32ToF32(regs[0]) + U32ToF32(regs[1])); return; }
        if (sym == "__aeabi_fsub") { regs[0] = F32ToU32(U32ToF32(regs[0]) - U32ToF32(regs[1])); return; }
        if (sym == "__aeabi_fmul") { regs[0] = F32ToU32(U32ToF32(regs[0]) * U32ToF32(regs[1])); return; }
        if (sym == "__aeabi_fdiv") { regs[0] = F32ToU32(U32ToF32(regs[0]) / U32ToF32(regs[1])); return; }
        if (sym == "__aeabi_fcmpeq") { regs[0] = (U32ToF32(regs[0]) == U32ToF32(regs[1])) ? 1 : 0; return; }
        if (sym == "__aeabi_fcmplt") { regs[0] = (U32ToF32(regs[0]) < U32ToF32(regs[1])) ? 1 : 0; return; }
        if (sym == "__aeabi_fcmple") { regs[0] = (U32ToF32(regs[0]) <= U32ToF32(regs[1])) ? 1 : 0; return; }
        if (sym == "__aeabi_fcmpgt") { regs[0] = (U32ToF32(regs[0]) > U32ToF32(regs[1])) ? 1 : 0; return; }
        if (sym == "__aeabi_fcmpge") { regs[0] = (U32ToF32(regs[0]) >= U32ToF32(regs[1])) ? 1 : 0; return; }
        if (sym == "__aeabi_fcmpun") {
            float a = U32ToF32(regs[0]), b = U32ToF32(regs[1]);
            regs[0] = (std::isnan(a) || std::isnan(b)) ? 1 : 0;
            return;
        }
        if (sym == "__aeabi_i2f") { regs[0] = F32ToU32(static_cast<float>(static_cast<int32_t>(regs[0]))); return; }
        if (sym == "__aeabi_ui2f") { regs[0] = F32ToU32(static_cast<float>(regs[0])); return; }
        if (sym == "__aeabi_f2iz") { regs[0] = static_cast<uint32_t>(static_cast<int32_t>(U32ToF32(regs[0]))); return; }
        if (sym == "__aeabi_f2d") {
            uint64_t d = F64ToU64(static_cast<double>(U32ToF32(regs[0])));
            regs[0] = static_cast<uint32_t>(d);
            regs[1] = static_cast<uint32_t>(d >> 32);
            return;
        }
        if (sym == "__aeabi_d2f") {
            regs[0] = F32ToU32(static_cast<float>(U64ToF64(PairToU64(regs[0], regs[1]))));
            return;
        }
        if (sym == "__aeabi_i2d") {
            uint64_t d = F64ToU64(static_cast<double>(static_cast<int32_t>(regs[0])));
            regs[0] = static_cast<uint32_t>(d);
            regs[1] = static_cast<uint32_t>(d >> 32);
            return;
        }
        if (sym == "__aeabi_ui2d") {
            uint64_t d = F64ToU64(static_cast<double>(regs[0]));
            regs[0] = static_cast<uint32_t>(d);
            regs[1] = static_cast<uint32_t>(d >> 32);
            return;
        }
        if (sym == "__aeabi_ul2d") {
            uint64_t d = F64ToU64(static_cast<double>(PairToU64(regs[0], regs[1])));
            regs[0] = static_cast<uint32_t>(d);
            regs[1] = static_cast<uint32_t>(d >> 32);
            return;
        }
        if (sym == "__aeabi_d2iz") {
            regs[0] = static_cast<uint32_t>(static_cast<int32_t>(U64ToF64(PairToU64(regs[0], regs[1]))));
            return;
        }
        if (sym == "__aeabi_d2uiz") {
            regs[0] = static_cast<uint32_t>(U64ToF64(PairToU64(regs[0], regs[1])));
            return;
        }
        if (sym == "__aeabi_dadd" || sym == "__aeabi_dsub" || sym == "__aeabi_dmul" || sym == "__aeabi_ddiv") {
            double a = U64ToF64(PairToU64(regs[0], regs[1]));
            double b = U64ToF64(PairToU64(regs[2], regs[3]));
            double res = (sym == "__aeabi_dadd") ? (a + b) : (sym == "__aeabi_dsub") ? (a - b) :
                         (sym == "__aeabi_dmul") ? (a * b) : (a / b);
            uint64_t u = F64ToU64(res);
            regs[0] = static_cast<uint32_t>(u);
            regs[1] = static_cast<uint32_t>(u >> 32);
            return;
        }
        if (sym == "__aeabi_dcmpeq" || sym == "__aeabi_dcmplt" || sym == "__aeabi_dcmple" ||
            sym == "__aeabi_dcmpgt" || sym == "__aeabi_dcmpge") {
            double a = U64ToF64(PairToU64(regs[0], regs[1]));
            double b = U64ToF64(PairToU64(regs[2], regs[3]));
            bool r = (sym == "__aeabi_dcmpeq") ? (a == b) : (sym == "__aeabi_dcmplt") ? (a < b) :
                     (sym == "__aeabi_dcmple") ? (a <= b) : (sym == "__aeabi_dcmpgt") ? (a > b) : (a >= b);
            regs[0] = r ? 1 : 0;
            return;
        }

        /* -------- libstdc++ _Rb_tree (std::map / std::set) -------- */
        if (sym == "_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_") {
            RbTree::InsertAndRebalance(mem_, regs[0] != 0, regs[1], regs[2], regs[3]);
            return;
        }
        if (sym == "_ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base" ||
            sym == "_ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base") {
            regs[0] = RbTree::Increment(mem_, regs[0]);
            return;
        }
        if (sym == "_ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base" ||
            sym == "_ZSt18_Rb_tree_decrementPKSt18_Rb_tree_node_base") {
            regs[0] = RbTree::Decrement(mem_, regs[0]);
            return;
        }

        /* -------- libstdc++ GNU COW std::string -------- */
        if (sym == "_ZNSsC1EPKcRKSaIcE") {
            make_gnu_string(regs[0], regs[1] ? mem_.ReadCString(regs[1]) : std::string());
            return;
        }
        if (sym == "_ZNSsC1EPKcjRKSaIcE") {
            std::string s(regs[2], '\0');
            for (uint32_t i = 0; i < regs[2]; ++i) s[i] = static_cast<char>(mem_.Read8(regs[1] + i));
            make_gnu_string(regs[0], s);
            return;
        }
        if (sym == "_ZNSsC1ERKSs") {
            make_gnu_string(regs[0], read_gnu_string(regs[1]));
            return;
        }
        if (sym == "_ZNSsC1ERKSsjj") {
            std::string s = read_gnu_string(regs[1]);
            uint32_t pos = regs[2], len = regs[3];
            if (pos > s.size()) pos = static_cast<uint32_t>(s.size());
            make_gnu_string(regs[0], s.substr(pos, len));
            return;
        }
        if (sym == "_ZNSsC1Ev") { make_gnu_string(regs[0], ""); return; }
        if (sym == "_ZNSsD1Ev" || sym == "_ZNSs4_Rep10_M_destroyERKSaIcE" ||
            sym == "_ZNSs4_Rep10_M_disposeERKSaIcE" || sym == "_ZNSs7reserveEj" ||
            sym == "_ZNSs12_M_leak_hardEv") {
            return;
        }
        if (sym == "_ZNSsaSEPKc" || sym == "_ZNSs6assignEPKc") {
            make_gnu_string(regs[0], regs[1] ? mem_.ReadCString(regs[1]) : std::string());
            return;
        }
        if (sym == "_ZNSs6assignEPKcj") {
            std::string s(regs[2], '\0');
            for (uint32_t i = 0; i < regs[2]; ++i) s[i] = static_cast<char>(mem_.Read8(regs[1] + i));
            make_gnu_string(regs[0], s);
            return;
        }
        if (sym == "_ZNSsaSERKSs" || sym == "_ZNSs6assignERKSs") {
            make_gnu_string(regs[0], read_gnu_string(regs[1]));
            return;
        }
        if (sym == "_ZNSs6appendERKSs" || sym == "_ZNSspLERKSs") {
            make_gnu_string(regs[0], read_gnu_string(regs[0]) + read_gnu_string(regs[1]));
            return;
        }
        if (sym == "_ZNSs6appendEPKc" || sym == "_ZNSspLEPKc") {
            make_gnu_string(regs[0], read_gnu_string(regs[0]) + mem_.ReadCString(regs[1]));
            return;
        }
        if (sym == "_ZNSs6appendEPKcj") {
            std::string cur = read_gnu_string(regs[0]);
            for (uint32_t i = 0; i < regs[2]; ++i) cur.push_back(static_cast<char>(mem_.Read8(regs[1] + i)));
            make_gnu_string(regs[0], cur);
            return;
        }
        if (sym == "_ZNSs6appendEjc") {
            std::string cur = read_gnu_string(regs[0]);
            cur.append(regs[1], static_cast<char>(regs[2] & 0xFF));
            make_gnu_string(regs[0], cur);
            return;
        }
        if (sym == "_ZNSs6insertEjPKcj") {
            std::string cur = read_gnu_string(regs[0]);
            std::string ins(regs[3], '\0');
            for (uint32_t i = 0; i < regs[3]; ++i) ins[i] = static_cast<char>(mem_.Read8(regs[2] + i));
            if (regs[1] <= cur.size()) cur.insert(regs[1], ins);
            make_gnu_string(regs[0], cur);
            return;
        }
        if (sym == "_ZNSs7replaceEjjPKcj") {
            std::string cur = read_gnu_string(regs[0]);
            uint32_t pos = regs[1], n1 = regs[2], s_ptr = regs[3], n2 = stack_arg(0);
            std::string rep(n2, '\0');
            for (uint32_t i = 0; i < n2; ++i) rep[i] = static_cast<char>(mem_.Read8(s_ptr + i));
            if (pos <= cur.size()) cur.replace(pos, n1, rep);
            make_gnu_string(regs[0], cur);
            return;
        }
        if (sym == "_ZNSs14_M_replace_auxEjjjc") {
            std::string cur = read_gnu_string(regs[0]);
            uint32_t pos = regs[1], n1 = regs[2], n2 = regs[3];
            char c = static_cast<char>(stack_arg(0) & 0xFF);
            if (pos <= cur.size()) cur.replace(pos, n1, n2, c);
            make_gnu_string(regs[0], cur);
            return;
        }
        if (sym == "_ZNSs4swapERSs") {
            uint32_t a = mem_.Read32(regs[0]), b = mem_.Read32(regs[1]);
            mem_.Write32(regs[0], b);
            mem_.Write32(regs[1], a);
            return;
        }
        if (sym == "_ZNKSs6substrEjj") {
            /* sret in r0, this in r1, pos in r2, n in r3 */
            std::string s = read_gnu_string(regs[1]);
            uint32_t pos = regs[2], n = regs[3];
            if (pos > s.size()) pos = static_cast<uint32_t>(s.size());
            make_gnu_string(regs[0], s.substr(pos, n));
            return;
        }
        if (sym == "_ZNKSs4findEPKcjj") {
            std::string s = read_gnu_string(regs[0]);
            std::string needle(regs[3], '\0');
            for (uint32_t i = 0; i < regs[3]; ++i) needle[i] = static_cast<char>(mem_.Read8(regs[1] + i));
            size_t pos = s.find(needle, regs[2]);
            regs[0] = (pos == std::string::npos) ? 0xFFFFFFFFu : static_cast<uint32_t>(pos);
            return;
        }
        if (sym == "_ZNKSs13find_first_ofEPKcjj") {
            std::string s = read_gnu_string(regs[0]);
            std::string chars(regs[3], '\0');
            for (uint32_t i = 0; i < regs[3]; ++i) chars[i] = static_cast<char>(mem_.Read8(regs[1] + i));
            size_t pos = s.find_first_of(chars, regs[2]);
            regs[0] = (pos == std::string::npos) ? 0xFFFFFFFFu : static_cast<uint32_t>(pos);
            return;
        }
        if (sym == "_ZNKSs17find_first_not_ofEPKcjj") {
            std::string s = read_gnu_string(regs[0]);
            std::string chars(regs[3], '\0');
            for (uint32_t i = 0; i < regs[3]; ++i) chars[i] = static_cast<char>(mem_.Read8(regs[1] + i));
            size_t pos = s.find_first_not_of(chars, regs[2]);
            regs[0] = (pos == std::string::npos) ? 0xFFFFFFFFu : static_cast<uint32_t>(pos);
            return;
        }
        if (sym == "_ZNKSs16find_last_not_ofEPKcjj") {
            std::string s = read_gnu_string(regs[0]);
            std::string chars(regs[3], '\0');
            for (uint32_t i = 0; i < regs[3]; ++i) chars[i] = static_cast<char>(mem_.Read8(regs[1] + i));
            size_t pos = s.find_last_not_of(chars, regs[2]);
            regs[0] = (pos == std::string::npos) ? 0xFFFFFFFFu : static_cast<uint32_t>(pos);
            return;
        }
        if (sym == "_ZNKSs7compareEPKc") {
            regs[0] = static_cast<uint32_t>(std::strcmp(read_gnu_string(regs[0]).c_str(), mem_.ReadCString(regs[1]).c_str()));
            return;
        }
        if (sym == "_ZNKSs7compareERKSs") {
            regs[0] = static_cast<uint32_t>(std::strcmp(read_gnu_string(regs[0]).c_str(), read_gnu_string(regs[1]).c_str()));
            return;
        }

        /* -------- Core libc memory / string / ctype / math / time -------- */
        if (sym == "memcpy" || sym == "memmove" || sym == "__aeabi_memcpy" ||
            sym == "__aeabi_memcpy4" || sym == "__aeabi_memcpy8" ||
            sym == "__aeabi_memmove" || sym == "__aeabi_memmove4") {
            uint32_t dst = regs[0], src = regs[1], n = regs[2];
            std::vector<uint8_t> tmp(n);
            mem_.ReadBuffer(src, tmp.data(), n);
            mem_.WriteBuffer(dst, tmp.data(), n);
            return;
        }
        if (sym == "memset" || sym == "SDL_memset" || sym == "__aeabi_memset" || sym == "__aeabi_memset4") {
            uint32_t dst = regs[0], val = regs[1], n = regs[2];
            if (sym.rfind("__aeabi_", 0) == 0) std::swap(val, n);
            for (uint32_t i = 0; i < n; ++i) mem_.Write8(dst + i, static_cast<uint8_t>(val & 0xFF));
            return;
        }
        if (sym == "__aeabi_memclr" || sym == "__aeabi_memclr4" || sym == "__aeabi_memclr8") {
            mem_.ZeroRange(regs[0], regs[1]);
            return;
        }
        if (sym == "memcmp") {
            int res = 0;
            for (uint32_t i = 0; i < regs[2]; ++i) {
                int da = mem_.Read8(regs[0] + i), db = mem_.Read8(regs[1] + i);
                if (da != db) { res = da - db; break; }
            }
            regs[0] = static_cast<uint32_t>(res);
            return;
        }
        if (sym == "memchr") {
            uint8_t target = static_cast<uint8_t>(regs[1] & 0xFF);
            for (uint32_t i = 0; i < regs[2]; ++i) {
                if (mem_.Read8(regs[0] + i) == target) { regs[0] = regs[0] + i; return; }
            }
            regs[0] = 0;
            return;
        }
        if (sym == "strlen") { regs[0] = static_cast<uint32_t>(mem_.ReadCString(regs[0], 65536).size()); return; }
        if (sym == "strcmp") { regs[0] = static_cast<uint32_t>(std::strcmp(mem_.ReadCString(regs[0]).c_str(), mem_.ReadCString(regs[1]).c_str())); return; }
        if (sym == "strncmp") { regs[0] = static_cast<uint32_t>(std::strncmp(mem_.ReadCString(regs[0], regs[2]).c_str(), mem_.ReadCString(regs[1], regs[2]).c_str(), regs[2])); return; }
        if (sym == "strcpy") { std::string s = mem_.ReadCString(regs[1], 65536); mem_.WriteBuffer(regs[0], s.c_str(), s.size() + 1); return; }
        if (sym == "strncpy") {
            bool ended = false;
            for (uint32_t i = 0; i < regs[2]; ++i) {
                uint8_t c = ended ? 0 : mem_.Read8(regs[1] + i);
                if (c == 0) ended = true;
                mem_.Write8(regs[0] + i, c);
            }
            return;
        }
        if (sym == "strcat") {
            std::string dst = mem_.ReadCString(regs[0], 65536);
            std::string src = mem_.ReadCString(regs[1], 65536);
            mem_.WriteBuffer(regs[0] + static_cast<uint32_t>(dst.size()), src.c_str(), src.size() + 1);
            return;
        }
        if (sym == "strchr") {
            uint8_t target = static_cast<uint8_t>(regs[1] & 0xFF);
            for (uint32_t i = 0; i < 65536; ++i) {
                uint8_t c = mem_.Read8(regs[0] + i);
                if (c == target) { regs[0] = regs[0] + i; return; }
                if (c == 0) break;
            }
            regs[0] = 0;
            return;
        }
        if (sym == "strstr") {
            std::string hay = mem_.ReadCString(regs[0], 65536);
            size_t pos = hay.find(mem_.ReadCString(regs[1]));
            regs[0] = (pos == std::string::npos) ? 0 : (regs[0] + static_cast<uint32_t>(pos));
            return;
        }
        if (sym == "strtol") {
            std::string s = mem_.ReadCString(regs[0]);
            char* end = nullptr;
            long v = std::strtol(s.c_str(), &end, static_cast<int>(regs[2]));
            if (regs[1]) mem_.Write32(regs[1], regs[0] + static_cast<uint32_t>(end - s.c_str()));
            regs[0] = static_cast<uint32_t>(v);
            return;
        }
        if (sym == "strtod") {
            std::string s = mem_.ReadCString(regs[0]);
            char* end = nullptr;
            double v = std::strtod(s.c_str(), &end);
            if (regs[1]) mem_.Write32(regs[1], regs[0] + static_cast<uint32_t>(end - s.c_str()));
            uint64_t u = F64ToU64(v);
            regs[0] = static_cast<uint32_t>(u);
            regs[1] = static_cast<uint32_t>(u >> 32);
            return;
        }
        if (sym == "isalpha") { regs[0] = std::isalpha(regs[0] & 0xFF) ? 1 : 0; return; }
        if (sym == "isspace") { regs[0] = std::isspace(regs[0] & 0xFF) ? 1 : 0; return; }
        if (sym == "toupper") { regs[0] = static_cast<uint32_t>(std::toupper(regs[0] & 0xFF)); return; }
        if (sym == "tolower") { regs[0] = static_cast<uint32_t>(std::tolower(regs[0] & 0xFF)); return; }
        if (sym == "strerror") {
            regs[0] = mem_.MakeCString(std::strerror(static_cast<int>(regs[0])));
            return;
        }
        if (sym == "getenv") { regs[0] = 0; return; }
        if (sym == "time") {
            time_t t = time(nullptr);
            if (regs[0]) mem_.Write32(regs[0], static_cast<uint32_t>(t));
            regs[0] = static_cast<uint32_t>(t);
            return;
        }
        if (sym == "gettimeofday") {
            struct timeval tv{};
            gettimeofday(&tv, nullptr);
            if (regs[0]) {
                mem_.Write32(regs[0], static_cast<uint32_t>(tv.tv_sec));
                mem_.Write32(regs[0] + 4, static_cast<uint32_t>(tv.tv_usec));
            }
            regs[0] = 0;
            return;
        }
        if (sym == "usleep") { usleep(regs[0]); regs[0] = 0; return; }
        if (sym == "srand") { srand(regs[0]); return; }
        if (sym == "rand") { regs[0] = static_cast<uint32_t>(rand()); return; }
        if (sym == "sysconf") { regs[0] = static_cast<uint32_t>(sysconf(static_cast<int>(regs[0]))); return; }

        /* -------- Math (libm) -------- */
        if (sym == "sinf") { regs[0] = F32ToU32(std::sin(U32ToF32(regs[0]))); return; }
        if (sym == "cosf") { regs[0] = F32ToU32(std::cos(U32ToF32(regs[0]))); return; }
        if (sym == "tanf") { regs[0] = F32ToU32(std::tan(U32ToF32(regs[0]))); return; }
        if (sym == "sincosf") {
            float x = U32ToF32(regs[0]);
            if (regs[1]) mem_.Write32(regs[1], F32ToU32(std::sin(x)));
            if (regs[2]) mem_.Write32(regs[2], F32ToU32(std::cos(x)));
            return;
        }
        if (sym == "sin" || sym == "cos" || sym == "sqrt" || sym == "ceil" || sym == "floor") {
            double x = U64ToF64(PairToU64(regs[0], regs[1]));
            double r = (sym == "sin") ? std::sin(x) : (sym == "cos") ? std::cos(x) :
                       (sym == "sqrt") ? std::sqrt(x) : (sym == "ceil") ? std::ceil(x) : std::floor(x);
            uint64_t u = F64ToU64(r);
            regs[0] = static_cast<uint32_t>(u);
            regs[1] = static_cast<uint32_t>(u >> 32);
            return;
        }
        if (sym == "pow" || sym == "atan2") {
            double a = U64ToF64(PairToU64(regs[0], regs[1]));
            double b = U64ToF64(PairToU64(regs[2], regs[3]));
            double r = (sym == "pow") ? std::pow(a, b) : std::atan2(a, b);
            uint64_t u = F64ToU64(r);
            regs[0] = static_cast<uint32_t>(u);
            regs[1] = static_cast<uint32_t>(u >> 32);
            return;
        }
        if (sym == "sincos") {
            double x = U64ToF64(PairToU64(regs[0], regs[1]));
            if (regs[2]) mem_.Write64(regs[2], F64ToU64(std::sin(x)));
            if (regs[3]) mem_.Write64(regs[3], F64ToU64(std::cos(x)));
            return;
        }

        /* -------- stdio / FILE* handles -------- */
        if (sym == "fopen") {
            std::string path = mem_.ReadCString(regs[0]);
            std::string mode = mem_.ReadCString(regs[1]);
            FILE* f = std::fopen(path.c_str(), mode.c_str());
            if (!f) { regs[0] = 0; return; }
            uint32_t h = next_file_handle_++;
            files_[h] = f;
            regs[0] = h;
            return;
        }
        if (sym == "fclose") {
            auto it = files_.find(regs[0]);
            if (it != files_.end()) { std::fclose(it->second); files_.erase(it); regs[0] = 0; }
            else regs[0] = static_cast<uint32_t>(EOF);
            return;
        }
        if (sym == "fread") {
            auto it = files_.find(regs[3]);
            if (it == files_.end()) { regs[0] = 0; return; }
            size_t total = static_cast<size_t>(regs[1]) * regs[2];
            std::vector<uint8_t> buf(total);
            size_t got = std::fread(buf.data(), regs[1], regs[2], it->second);
            mem_.WriteBuffer(regs[0], buf.data(), got * regs[1]);
            regs[0] = static_cast<uint32_t>(got);
            return;
        }
        if (sym == "fwrite") {
            auto it = files_.find(regs[3]);
            if (it == files_.end()) { regs[0] = 0; return; }
            size_t total = static_cast<size_t>(regs[1]) * regs[2];
            std::vector<uint8_t> buf(total);
            mem_.ReadBuffer(regs[0], buf.data(), total);
            regs[0] = static_cast<uint32_t>(std::fwrite(buf.data(), regs[1], regs[2], it->second));
            return;
        }
        if (sym == "fseek") {
            auto it = files_.find(regs[0]);
            regs[0] = (it != files_.end()) ? static_cast<uint32_t>(std::fseek(it->second, static_cast<long>(regs[1]), static_cast<int>(regs[2]))) : static_cast<uint32_t>(-1);
            return;
        }
        if (sym == "ftell") {
            auto it = files_.find(regs[0]);
            regs[0] = (it != files_.end()) ? static_cast<uint32_t>(std::ftell(it->second)) : static_cast<uint32_t>(-1);
            return;
        }
        if (sym == "rewind") {
            auto it = files_.find(regs[0]);
            if (it != files_.end()) std::rewind(it->second);
            return;
        }
        if (sym == "ferror") {
            auto it = files_.find(regs[0]);
            regs[0] = (it != files_.end()) ? static_cast<uint32_t>(std::ferror(it->second)) : 1;
            return;
        }
        if (sym == "fgetc") {
            auto it = files_.find(regs[0]);
            regs[0] = (it != files_.end()) ? static_cast<uint32_t>(std::fgetc(it->second)) : static_cast<uint32_t>(EOF);
            return;
        }
        if (sym == "fputc") {
            auto it = files_.find(regs[1]);
            regs[0] = (it != files_.end()) ? static_cast<uint32_t>(std::fputc(static_cast<int>(regs[0]), it->second)) : static_cast<uint32_t>(EOF);
            return;
        }
        if (sym == "fflush") {
            auto it = files_.find(regs[0]);
            if (it != files_.end()) std::fflush(it->second);
            regs[0] = 0;
            return;
        }
        if (sym == "puts" || sym == "fprintf" || sym == "vfprintf" || sym == "syslog") {
            uint32_t fmt_ptr = (sym == "puts") ? regs[0] : regs[1];
            LOGI("[guest] %s: %s", sym.c_str(), mem_.ReadCString(fmt_ptr, 512).c_str());
            regs[0] = 0;
            return;
        }
        if (sym == "snprintf" || sym == "sprintf" || sym == "vsnprintf") {
            uint32_t dst = regs[0];
            uint32_t cap = (sym == "sprintf") ? 4096u : regs[1];
            std::string fmt = mem_.ReadCString((sym == "sprintf") ? regs[1] : regs[2], 1024);
            if (cap > 0) {
                size_t n = std::min(fmt.size(), static_cast<size_t>(cap - 1));
                mem_.WriteBuffer(dst, fmt.c_str(), n);
                mem_.Write8(dst + static_cast<uint32_t>(n), 0);
            }
            regs[0] = static_cast<uint32_t>(fmt.size());
            return;
        }

        /* -------- SDL2 -------- */
        if (sym == "SDL_Init") { regs[0] = static_cast<uint32_t>(SDL_Init(regs[0])); return; }
        if (sym == "SDL_InitSubSystem") { regs[0] = static_cast<uint32_t>(SDL_InitSubSystem(regs[0])); return; }
        if (sym == "SDL_Quit") { SDL_Quit(); return; }
        if (sym == "SDL_SetHint") {
            regs[0] = SDL_SetHint(mem_.ReadCString(regs[0]).c_str(), mem_.ReadCString(regs[1]).c_str()) ? 1 : 0;
            return;
        }
        if (sym == "SDL_GetError") {
            const char* e = SDL_GetError();
            regs[0] = mem_.MakeCString(e ? e : "");
            return;
        }
        if (sym == "SDL_Delay") { SDL_Delay(regs[0]); return; }
        if (sym == "SDL_GL_SetAttribute") {
            regs[0] = static_cast<uint32_t>(SDL_GL_SetAttribute(static_cast<SDL_GLattr>(regs[0]), static_cast<int>(regs[1])));
            return;
        }
        if (sym == "SDL_GL_GetAttribute") {
            int val = 0;
            int rc = SDL_GL_GetAttribute(static_cast<SDL_GLattr>(regs[0]), &val);
            if (regs[1]) mem_.Write32(regs[1], static_cast<uint32_t>(val));
            regs[0] = static_cast<uint32_t>(rc);
            return;
        }
        if (sym == "SDL_CreateWindow") {
            std::string title = mem_.ReadCString(regs[0]);
            int x = static_cast<int>(regs[1]), y = static_cast<int>(regs[2]), w = static_cast<int>(regs[3]);
            int h = static_cast<int>(stack_arg(0));
            uint32_t flags = stack_arg(1);
            host_window_ = SDL_CreateWindow(title.c_str(), x, y, w, h, flags | SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
            LOGI("SDL_CreateWindow(\"%s\", %dx%d) -> %p", title.c_str(), w, h, host_window_);
            regs[0] = host_window_ ? 0x50000001u : 0u;
            return;
        }
        if (sym == "SDL_DestroyWindow") {
            if (host_window_) { SDL_DestroyWindow(host_window_); host_window_ = nullptr; }
            return;
        }
        if (sym == "SDL_GL_CreateContext") {
            host_glctx_ = host_window_ ? SDL_GL_CreateContext(host_window_) : nullptr;
            LOGI("SDL_GL_CreateContext -> %p", host_glctx_);
            regs[0] = host_glctx_ ? 0x50000002u : 0u;
            return;
        }
        if (sym == "SDL_GL_DeleteContext") {
            if (host_glctx_) { SDL_GL_DeleteContext(host_glctx_); host_glctx_ = nullptr; }
            return;
        }
        if (sym == "SDL_GL_MakeCurrent") {
            regs[0] = (host_window_ && host_glctx_) ? static_cast<uint32_t>(SDL_GL_MakeCurrent(host_window_, host_glctx_)) : 0;
            return;
        }
        if (sym == "SDL_GL_SwapWindow") {
            if (host_window_) {
                SDL_GL_SwapWindow(host_window_);
                ++frame_count_;
                if (frame_count_ <= 5 || frame_count_ % 120 == 0) {
                    LOGI("SDL_GL_SwapWindow frame #%u", frame_count_);
                }
            }
            webos_limit_fps();
            return;
        }
        if (sym == "SDL_PollEvent") {
            SDL_Event ev{};
            if (!SDL_PollEvent(&ev)) { regs[0] = 0; return; }
            if (regs[0]) {
                mem_.ZeroRange(regs[0], 56);
                mem_.Write32(regs[0] + 0, ev.type);
                mem_.Write32(regs[0] + 4, ev.common.timestamp);
                if (ev.type == SDL_MOUSEMOTION) {
                    mem_.Write32(regs[0] + 8, ev.motion.windowID);
                    mem_.Write32(regs[0] + 12, ev.motion.which);
                    mem_.Write32(regs[0] + 16, ev.motion.state);
                    mem_.Write32(regs[0] + 20, static_cast<uint32_t>(ev.motion.x));
                    mem_.Write32(regs[0] + 24, static_cast<uint32_t>(ev.motion.y));
                    mem_.Write32(regs[0] + 28, static_cast<uint32_t>(ev.motion.xrel));
                    mem_.Write32(regs[0] + 32, static_cast<uint32_t>(ev.motion.yrel));
                } else if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP) {
                    mem_.Write32(regs[0] + 8, ev.button.windowID);
                    mem_.Write32(regs[0] + 12, ev.button.which);
                    mem_.Write8(regs[0] + 16, ev.button.button);
                    mem_.Write8(regs[0] + 17, ev.button.state);
                    mem_.Write8(regs[0] + 18, ev.button.clicks);
                    mem_.Write32(regs[0] + 20, static_cast<uint32_t>(ev.button.x));
                    mem_.Write32(regs[0] + 24, static_cast<uint32_t>(ev.button.y));
                } else if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
                    mem_.Write32(regs[0] + 8, ev.key.windowID);
                    mem_.Write8(regs[0] + 12, ev.key.state);
                    mem_.Write8(regs[0] + 13, ev.key.repeat);
                    mem_.Write32(regs[0] + 16, static_cast<uint32_t>(ev.key.keysym.scancode));
                    mem_.Write32(regs[0] + 20, static_cast<uint32_t>(ev.key.keysym.sym));
                    mem_.Write16(regs[0] + 24, ev.key.keysym.mod);
                }
            }
            regs[0] = 1;
            return;
        }
        if (sym == "SDL_JoystickEventState") { regs[0] = SDL_JoystickEventState(static_cast<int>(regs[0])); return; }
        if (sym == "SDL_GameControllerEventState") { regs[0] = SDL_GameControllerEventState(static_cast<int>(regs[0])); return; }
        if (sym == "SDL_ShowCursor") { regs[0] = SDL_ShowCursor(static_cast<int>(regs[0])); return; }
        if (sym == "SDL_CreateCursor" || sym == "SDL_GetCursor") { regs[0] = 0; return; }
        if (sym == "SDL_FreeCursor" || sym == "SDL_SetCursor") { return; }
        if (sym == "SDL_OpenAudio" || sym == "SDL_CloseAudio" || sym == "SDL_PauseAudio" || sym == "SDL_MixAudio") {
            regs[0] = 0;
            return;
        }

        /* -------- NDL_Media -------- */
        if (sym == "NDL_MediaInit") { regs[0] = static_cast<uint32_t>(NDL_MediaInit(mem_.ReadCString(regs[0]).c_str())); return; }
        if (sym == "NDL_MediaQuit") { regs[0] = static_cast<uint32_t>(NDL_MediaQuit()); return; }
        if (sym == "NDL_MediaLoad") { regs[0] = static_cast<uint32_t>(NDL_MediaLoad(mem_.ReadCString(regs[0]).c_str(), nullptr)); return; }
        if (sym == "NDL_MediaUnload") { regs[0] = static_cast<uint32_t>(NDL_MediaUnload()); return; }
        if (sym == "NDL_MediaPlay") { regs[0] = static_cast<uint32_t>(NDL_MediaPlay()); return; }
        if (sym == "NDL_MediaPause") { regs[0] = static_cast<uint32_t>(NDL_MediaPause()); return; }
        if (sym == "NDL_MediaSeekTo") { regs[0] = static_cast<uint32_t>(NDL_MediaSeekTo(static_cast<int>(regs[0]))); return; }
        if (sym == "NDL_MediaSubscribeEvents") { regs[0] = 0; return; }
        if (sym == "NDL_MediaGetError") {
            const char* e = NDL_MediaGetError();
            regs[0] = mem_.MakeCString(e ? e : "");
            return;
        }

        /* -------- OpenGL ES 2.0 -------- */
        if (sym == "glViewport") { glViewport(regs[0], regs[1], regs[2], regs[3]); return; }
        if (sym == "glClearColor") { glClearColor(U32ToF32(regs[0]), U32ToF32(regs[1]), U32ToF32(regs[2]), U32ToF32(regs[3])); return; }
        if (sym == "glClear") { glClear(regs[0]); return; }
        if (sym == "glClearStencil") { glClearStencil(regs[0]); return; }
        if (sym == "glEnable") { glEnable(regs[0]); return; }
        if (sym == "glDisable") { glDisable(regs[0]); return; }
        if (sym == "glBlendFunc") { glBlendFunc(regs[0], regs[1]); return; }
        if (sym == "glBlendEquation") { glBlendEquation(regs[0]); return; }
        if (sym == "glColorMask") { glColorMask(regs[0], regs[1], regs[2], regs[3]); return; }
        if (sym == "glDepthMask") { glDepthMask(regs[0]); return; }
        if (sym == "glStencilMask") { glStencilMask(regs[0]); return; }
        if (sym == "glStencilFunc") { glStencilFunc(regs[0], regs[1], regs[2]); return; }
        if (sym == "glStencilOp") { glStencilOp(regs[0], regs[1], regs[2]); return; }
        if (sym == "glCullFace") { glCullFace(regs[0]); return; }
        if (sym == "glFrontFace") { glFrontFace(regs[0]); return; }
        if (sym == "glFlush") { glFlush(); return; }
        if (sym == "glGetError") { regs[0] = glGetError(); return; }
        if (sym == "glActiveTexture") { glActiveTexture(regs[0]); return; }
        if (sym == "glBindTexture") { glBindTexture(regs[0], regs[1]); return; }
        if (sym == "glBindFramebuffer") { glBindFramebuffer(regs[0], regs[1]); return; }
        if (sym == "glTexParameteri") { glTexParameteri(regs[0], regs[1], regs[2]); return; }
        if (sym == "glTexParameterf") { glTexParameterf(regs[0], regs[1], U32ToF32(regs[2])); return; }
        if (sym == "glGenTextures") {
            uint32_t n = regs[0], ptr = regs[1];
            std::vector<GLuint> ids(n);
            glGenTextures(static_cast<GLsizei>(n), ids.data());
            for (uint32_t i = 0; i < n; ++i) mem_.Write32(ptr + i * 4, ids[i]);
            return;
        }
        if (sym == "glDeleteTextures") {
            uint32_t n = regs[0], ptr = regs[1];
            std::vector<GLuint> ids(n);
            for (uint32_t i = 0; i < n; ++i) ids[i] = mem_.Read32(ptr + i * 4);
            glDeleteTextures(static_cast<GLsizei>(n), ids.data());
            return;
        }
        if (sym == "glTexImage2D") {
            GLenum target = regs[0], level = regs[1], internalformat = regs[2];
            GLsizei width = static_cast<GLsizei>(regs[3]);
            GLsizei height = static_cast<GLsizei>(stack_arg(0));
            GLint border = static_cast<GLint>(stack_arg(1));
            GLenum format = stack_arg(2), type = stack_arg(3);
            uint32_t pixels = stack_arg(4);
            std::vector<uint8_t> buf;
            const void* host_ptr = nullptr;
            if (pixels && width > 0 && height > 0) {
                size_t sz = static_cast<size_t>(width) * height * GlTexBytesPerPixel(format, type);
                buf.resize(sz);
                mem_.ReadBuffer(pixels, buf.data(), sz);
                host_ptr = buf.data();
            }
            glTexImage2D(target, level, internalformat, width, height, border, format, type, host_ptr);
            return;
        }
        if (sym == "glCreateShader") { regs[0] = glCreateShader(regs[0]); return; }
        if (sym == "glDeleteShader") { glDeleteShader(regs[0]); return; }
        if (sym == "glCompileShader") { glCompileShader(regs[0]); return; }
        if (sym == "glShaderSource") {
            GLuint shader = regs[0];
            GLsizei count = static_cast<GLsizei>(regs[1]);
            uint32_t str_arr = regs[2], len_arr = regs[3];
            std::vector<std::string> owned(count);
            std::vector<const GLchar*> ptrs(count);
            std::vector<GLint> lens(count);
            for (GLsizei i = 0; i < count; ++i) {
                uint32_t sp = mem_.Read32(str_arr + i * 4);
                int32_t l = len_arr ? static_cast<int32_t>(mem_.Read32(len_arr + i * 4)) : -1;
                owned[i] = (l >= 0) ? mem_.ReadCString(sp, static_cast<size_t>(l)) : mem_.ReadCString(sp, 65536);
                ptrs[i] = owned[i].c_str();
                lens[i] = (l >= 0) ? l : static_cast<GLint>(owned[i].size());
            }
            glShaderSource(shader, count, ptrs.data(), lens.data());
            return;
        }
        if (sym == "glGetShaderiv") {
            GLint val = 0;
            glGetShaderiv(regs[0], regs[1], &val);
            if (regs[2]) mem_.Write32(regs[2], static_cast<uint32_t>(val));
            return;
        }
        if (sym == "glGetShaderInfoLog" || sym == "glGetProgramInfoLog") {
            GLsizei max_len = static_cast<GLsizei>(regs[1]);
            std::vector<char> buf(std::max(1, max_len));
            GLsizei out_len = 0;
            if (sym == "glGetShaderInfoLog") glGetShaderInfoLog(regs[0], max_len, &out_len, buf.data());
            else glGetProgramInfoLog(regs[0], max_len, &out_len, buf.data());
            if (regs[2]) mem_.Write32(regs[2], static_cast<uint32_t>(out_len));
            if (regs[3] && out_len >= 0) mem_.WriteBuffer(regs[3], buf.data(), static_cast<size_t>(out_len + 1));
            return;
        }
        if (sym == "glCreateProgram") { regs[0] = glCreateProgram(); return; }
        if (sym == "glDeleteProgram") { glDeleteProgram(regs[0]); return; }
        if (sym == "glAttachShader") { glAttachShader(regs[0], regs[1]); return; }
        if (sym == "glLinkProgram") { glLinkProgram(regs[0]); return; }
        if (sym == "glUseProgram") { glUseProgram(regs[0]); return; }
        if (sym == "glGetAttribLocation") { regs[0] = static_cast<uint32_t>(glGetAttribLocation(regs[0], mem_.ReadCString(regs[1]).c_str())); return; }
        if (sym == "glGetUniformLocation") { regs[0] = static_cast<uint32_t>(glGetUniformLocation(regs[0], mem_.ReadCString(regs[1]).c_str())); return; }
        if (sym == "glUniform1i") { glUniform1i(regs[0], regs[1]); return; }
        if (sym == "glUniform1f") { glUniform1f(regs[0], U32ToF32(regs[1])); return; }
        if (sym == "glUniform2f") { glUniform2f(regs[0], U32ToF32(regs[1]), U32ToF32(regs[2])); return; }
        if (sym == "glUniform3f") { glUniform3f(regs[0], U32ToF32(regs[1]), U32ToF32(regs[2]), U32ToF32(regs[3])); return; }
        if (sym == "glUniform4f") { glUniform4f(regs[0], U32ToF32(regs[1]), U32ToF32(regs[2]), U32ToF32(regs[3]), U32ToF32(stack_arg(0))); return; }
        if (sym == "glUniform1fv" || sym == "glUniform2fv" || sym == "glUniform3fv" || sym == "glUniform4fv" || sym == "glUniformMatrix4fv") {
            GLint loc = static_cast<GLint>(regs[0]);
            GLsizei count = static_cast<GLsizei>(regs[1]);
            bool is_mat = (sym == "glUniformMatrix4fv");
            int comps = is_mat ? 16 : (sym[9] - '0');
            uint32_t val_ptr = is_mat ? regs[3] : regs[2];
            std::vector<GLfloat> buf(static_cast<size_t>(count) * comps);
            mem_.ReadBuffer(val_ptr, buf.data(), buf.size() * sizeof(GLfloat));
            if (is_mat) glUniformMatrix4fv(loc, count, static_cast<GLboolean>(regs[2]), buf.data());
            else if (comps == 1) glUniform1fv(loc, count, buf.data());
            else if (comps == 2) glUniform2fv(loc, count, buf.data());
            else if (comps == 3) glUniform3fv(loc, count, buf.data());
            else glUniform4fv(loc, count, buf.data());
            return;
        }
        if (sym == "glEnableVertexAttribArray") {
            if (regs[0] < attribs_.size()) attribs_[regs[0]].enabled = true;
            glEnableVertexAttribArray(regs[0]);
            return;
        }
        if (sym == "glDisableVertexAttribArray") {
            if (regs[0] < attribs_.size()) attribs_[regs[0]].enabled = false;
            glDisableVertexAttribArray(regs[0]);
            return;
        }
        if (sym == "glVertexAttribPointer") {
            if (regs[0] < attribs_.size()) {
                attribs_[regs[0]].size = static_cast<GLint>(regs[1]);
                attribs_[regs[0]].type = regs[2];
                attribs_[regs[0]].normalized = static_cast<GLboolean>(regs[3]);
                attribs_[regs[0]].stride = static_cast<GLsizei>(stack_arg(0));
                attribs_[regs[0]].guest_ptr = stack_arg(1);
            }
            return;
        }
        if (sym == "glDrawArrays") {
            GLenum mode = regs[0];
            GLint first = static_cast<GLint>(regs[1]);
            GLsizei count = static_cast<GLsizei>(regs[2]);
            std::array<std::vector<uint8_t>, 16> scratch;
            for (size_t i = 0; i < attribs_.size(); ++i) {
                auto& a = attribs_[i];
                if (!a.enabled || !a.guest_ptr) continue;
                size_t elem_sz = static_cast<size_t>(a.size) * GlTypeSize(a.type);
                size_t step = a.stride ? static_cast<size_t>(a.stride) : elem_sz;
                size_t bytes = static_cast<size_t>(first + count) * step;
                scratch[i].resize(bytes);
                mem_.ReadBuffer(a.guest_ptr, scratch[i].data(), bytes);
                glVertexAttribPointer(static_cast<GLuint>(i), a.size, a.type, a.normalized, a.stride, scratch[i].data());
            }
            glDrawArrays(mode, first, count);
            return;
        }
        if (sym == "glDrawElements") {
            GLenum mode = regs[0];
            GLsizei count = static_cast<GLsizei>(regs[1]);
            GLenum type = regs[2];
            uint32_t idx_ptr = regs[3];
            size_t idx_sz = GlTypeSize(type);
            std::vector<uint8_t> idx_buf(static_cast<size_t>(count) * idx_sz);
            mem_.ReadBuffer(idx_ptr, idx_buf.data(), idx_buf.size());
            uint32_t max_idx = 0;
            for (GLsizei i = 0; i < count; ++i) {
                uint32_t v = (type == GL_UNSIGNED_BYTE) ? idx_buf[i] :
                             reinterpret_cast<uint16_t*>(idx_buf.data())[i];
                if (v > max_idx) max_idx = v;
            }
            std::array<std::vector<uint8_t>, 16> scratch;
            for (size_t i = 0; i < attribs_.size(); ++i) {
                auto& a = attribs_[i];
                if (!a.enabled || !a.guest_ptr) continue;
                size_t elem_sz = static_cast<size_t>(a.size) * GlTypeSize(a.type);
                size_t step = a.stride ? static_cast<size_t>(a.stride) : elem_sz;
                size_t bytes = static_cast<size_t>(max_idx + 1) * step;
                scratch[i].resize(bytes);
                mem_.ReadBuffer(a.guest_ptr, scratch[i].data(), bytes);
                glVertexAttribPointer(static_cast<GLuint>(i), a.size, a.type, a.normalized, a.stride, scratch[i].data());
            }
            glDrawElements(mode, count, type, idx_buf.data());
            return;
        }

        LOGW("Unhandled HLE import '%s'(r0=0x%08x, r1=0x%08x, r2=0x%08x, r3=0x%08x) lr=0x%08x",
             sym.c_str(), regs[0], regs[1], regs[2], regs[3], regs[14]);
        halted_ = true;
        jit_->HaltExecution();
    }

private:
    GuestMemory& mem_;
    HleStubTable& stubs_;
    Dynarmic::A32::Jit* jit_ = nullptr;
    uint32_t guest_argv_ = 0;
    uint32_t guest_argc_ = 0;
    uint32_t guest_errno_addr_ = 0;
    uint64_t ticks_left_ = 1000000;
    uint32_t pending_pc_ = 0;
    bool has_pending_pc_ = false;
    bool halted_ = false;
    int exit_code_ = 0;

    uint32_t next_file_handle_ = 0x40000001u;
    std::unordered_map<uint32_t, FILE*> files_;
    SDL_Window* host_window_ = nullptr;
    SDL_GLContext host_glctx_ = nullptr;
    uint32_t frame_count_ = 0;
    std::array<GuestAttribArray, 16> attribs_{};
};

void ApplyRelTable(GuestMemory& mem, HleStubTable& stubs, uint32_t load_bias,
                   uint32_t rel_addr, uint32_t rel_size, uint32_t rel_ent,
                   uint32_t symtab_addr, uint32_t strtab_addr,
                   const char* label) {
    if (!rel_addr || !rel_size || !rel_ent) return;
    uint32_t count = rel_size / rel_ent;
    uint32_t patched_rel = 0, patched_hle = 0, patched_def = 0;

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t entry_addr = rel_addr + i * rel_ent;
        uint32_t r_offset = mem.Read32(entry_addr);
        uint32_t r_info = mem.Read32(entry_addr + 4);
        uint32_t r_type = r_info & 0xFFu;
        uint32_t r_sym = r_info >> 8;
        uint32_t target = r_offset + load_bias;

        if (r_type == kRArmRelative) {
            mem.Write32(target, mem.Read32(target) + load_bias);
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
                if (r_type == kRArmAbs32) mem.Write32(target, mem.Read32(target) + resolved);
                else mem.Write32(target, resolved);
                ++patched_def;
            } else if (!name.empty()) {
                uint32_t stub = stubs.GetOrCreate(name);
                if (r_type != kRArmCopy) mem.Write32(target, stub);
                ++patched_hle;
            }
        }
    }

    LOGI("Relocations [%s]: total=%u relative=%u defined=%u hle_stubs=%u",
         label, count, patched_rel, patched_def, patched_hle);
}

bool LoadArm32Elf(const char* elf_path, GuestMemory& mem, HleStubTable& stubs, uint32_t& entry_out) {
    FILE* f = fopen(elf_path, "rb");
    if (!f) { LOGE("Failed to open ELF: %s", elf_path); return false; }

    Elf32_Ehdr ehdr{};
    if (fread(&ehdr, 1, sizeof(ehdr), f) != sizeof(ehdr)) { fclose(f); return false; }
    if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS32 || ehdr.e_machine != EM_ARM) {
        fclose(f);
        LOGE("Not a 32-bit ARM ELF: %s", elf_path);
        return false;
    }

    std::vector<Elf32_Phdr> phdrs(ehdr.e_phnum);
    if (fseek(f, ehdr.e_phoff, SEEK_SET) != 0 ||
        fread(phdrs.data(), sizeof(Elf32_Phdr), ehdr.e_phnum, f) != ehdr.e_phnum) {
        fclose(f);
        return false;
    }

    uint32_t load_bias = (ehdr.e_type == ET_DYN) ? 0x00400000u : 0u;
    uint32_t dyn_vaddr = 0, dyn_memsz = 0;

    for (const auto& ph : phdrs) {
        if (ph.p_type == PT_DYNAMIC) { dyn_vaddr = ph.p_vaddr + load_bias; dyn_memsz = ph.p_memsz; continue; }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        std::vector<uint8_t> buf(ph.p_filesz);
        if (ph.p_filesz > 0) {
            if (fseek(f, ph.p_offset, SEEK_SET) != 0 || fread(buf.data(), 1, ph.p_filesz, f) != ph.p_filesz) {
                fclose(f);
                return false;
            }
            mem.WriteBuffer(ph.p_vaddr + load_bias, buf.data(), ph.p_filesz);
        }
        if (ph.p_memsz > ph.p_filesz) mem.ZeroRange(ph.p_vaddr + load_bias + ph.p_filesz, ph.p_memsz - ph.p_filesz);
        LOGI("Mapped guest PT_LOAD: vaddr=0x%08x filesz=0x%x memsz=0x%x",
             ph.p_vaddr + load_bias, ph.p_filesz, ph.p_memsz);
    }
    fclose(f);

    if (dyn_vaddr && dyn_memsz >= sizeof(Elf32_Dyn)) {
        uint32_t symtab = 0, strtab = 0, rel = 0, relsz = 0, relent = sizeof(Elf32_Rel), jmprel = 0, pltrelsz = 0;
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
        ApplyRelTable(mem, stubs, load_bias, rel, relsz, relent, symtab, strtab, "DT_REL");
        ApplyRelTable(mem, stubs, load_bias, jmprel, pltrelsz, relent, symtab, strtab, "DT_JMPREL");
        LOGI("Total HLE stubs allocated: %zu", stubs.count());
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
    if (!LoadArm32Elf(elf_path, mem, stubs, entry)) return 1;

    mem.ZeroRange(kGuestStackTop - kGuestStackSize, kGuestStackSize);

    uint32_t arg0_addr = mem.MakeCString(elf_path);
    uint32_t argv_addr = mem.Alloc(8, 4);
    mem.Write32(argv_addr, arg0_addr);
    mem.Write32(argv_addr + 4, 0);

    uint32_t sp = kGuestStackTop - 32;
    mem.Write32(sp + 0, 1);
    mem.Write32(sp + 4, arg0_addr);
    mem.Write32(sp + 8, 0);
    mem.Write32(sp + 12, 0);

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
    if (entry & 1u) jit.SetCpsr(jit.Cpsr() | (1u << 5));

    LOGI("dynarmic A32 JIT initialized for %s (entry=0x%08x, sp=0x%08x)", elf_path, entry, sp);

    while (!cb.halted()) {
        cb.ResetSlice(5000000);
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
