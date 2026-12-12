#pragma once

#include <libk/types.hpp>
#include <optional>
#include <uapi/riscv64.h>

/*
 * 本项目采用低半区域：用于用户地址: 0x0000000000000000～0x0000003FFFFFFFFF （根页表0~255项pte）
 *          高半区域：用于内核地址: 0xFFFFFFC000000000～0xFFFFFFFFFFFFFFFF  (根页表256~511项pte)
 */

namespace arch {
/* Ptlevels = 3 ->三级页表， 
 * PtBits = 9 -> 每级用9 bit选择条目, 2^9 = 512
 * Ptes = 512 -> 每级表使用512个条目
 */
inline constexpr int PtLevels = 3, PtBits = 9;
inline constexpr usize Ptes = usize{1} << PtBits;
inline constexpr usize PtUserBegin = RISCV64_LOW_GUARD_END;
/*用户地址空间上界- 1<<38 - 256 GiB - sv39低地址空间[0, 0x0000004000000000)*/
inline constexpr usize PtUserEnd = usize{1} << (12 + PtBits * PtLevels - 1);
inline constexpr usize IoBegin = 4096; // // IOVA 从一个页面之后开始；接口传入地址 0 表示自动选择映射位置
// 第一阶段 Sv39 I/O 地址翻译使用连续的低半部规范地址区间，上界不包含。
inline constexpr usize IoEnd = usize{1} << (12 + PtBits * PtLevels - 1);
/*内核空间地址开始，sv39 高半部地址空间[0xffffffc000000000, 0xffffffffffffffff]*/
inline constexpr usize PtKernelBegin = ~(PtUserEnd - 1);
constexpr bool pt_canonical(usize addr) noexcept {
    return addr < PtUserEnd || addr >= PtKernelBegin;
}
auto pt_token(usize ppn) noexcept -> usize;
void load_root(usize satp) noexcept;
auto asid_mask() noexcept -> usize;
auto tagged_root(usize satp, usize asid) noexcept -> usize;
void flush_tlb(usize asid) noexcept;
void flush_tlb_page(usize address, usize asid) noexcept;
bool flush_remote(usize hart) noexcept;
bool root_active(usize satp) noexcept;
void flush_tlb_all() noexcept;

/* 按权限位顺序(4bit ~ 1bit)编码：U X W R*/
/* Ro = 可读, Rw = 可读可写，Rx = 可读可执行，UserRo = 用户页面可读
 * UserRw = 用户页面可读可写，UserRx = 用户页面可读可执行
 * UserX = 用户页面仅可执行
 */
enum class PtPerm : u8 { Ro = 1, Rw = 3, Rx = 5, UserRo = 9, UserRw = 11, UserRx = 13, UserX = 12 };

// Sv39 encoding takes physical page numbers; no allocator ownership or address policy.
class Pte {
public:
    static constexpr usize PhysicalPages = usize{1} << 44;
    constexpr Pte() noexcept = default;
    static constexpr auto from_raw(u64 bits) noexcept -> Pte { return Pte{bits}; }
    
    /* 
     * 构造一条页表非叶项：page->目标物理页框号
     * 告诉硬件“下一张页表在哪个物理页”
     */
    static constexpr auto non_leaf(usize page) noexcept -> std::optional<Pte> {
        auto ppn = encode(page);
        return ppn ? std::optional{Pte{*ppn | Valid}} : std::nullopt;
    }
    /*
     * 构造一条页表叶项：page->目标物理页框号，perms->访问权限，warm->是否预设A/D位
     * 叶项：告诉硬件“目标数据在哪个物理页，以及访问权限”
     */
    static constexpr auto leaf(usize page, PtPerm perms, bool warm = true) noexcept
        -> std::optional<Pte> {
        auto ppn = encode(page);
        return ppn ? std::optional{Pte{*ppn | (u64(perms) << 1) | Valid | (warm ? Used : 0)}}
                   : std::nullopt;
    }
    auto load() const noexcept -> Pte {
        Pte value;
        __atomic_load(this, &value, __ATOMIC_ACQUIRE);
        return value;
    }
    void store(Pte value) noexcept { __atomic_store(this, &value, __ATOMIC_RELEASE); }
    auto exchange(Pte value) noexcept -> Pte {
        Pte old;
        __atomic_exchange(this, &value, &old, __ATOMIC_ACQ_REL);
        return old;
    }
    // Software serializes mutations; CAS folds in concurrent hardware A/D writes.
    template <class F> auto update(F f) noexcept -> Pte {
        auto old = load();
        for (;;) {
            auto next = f(old);
            if (__atomic_compare_exchange(this, &old, &next, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE))
                return old;
        }
    }
    constexpr auto raw() const noexcept -> u64 { return bits_; }
    constexpr bool accessed() const noexcept { return bits_ & Accessed; }
    constexpr bool dirty() const noexcept { return bits_ & Dirty; }
    constexpr bool valid() const noexcept { return bits_ & Valid; }
 
    /*is_leaf / is_non_leaf 仅为识别叶项/非叶项的基础判断，实际叶项/非叶项判断还包括标志位的判断-> next_table_page/leaf_page */
    constexpr bool is_leaf() const noexcept {
        const auto rwx = bits_ & Rwx;
        /*叶子节点含义：合法-valid, r/w/x 不为0, 不能有非法组合(w=1,r=0,即可写但不可读)
         * (rwx & 6) != 4 -> &6 选中 R/W两位， != 4 这里的4 对应 w=1,r=0 
         */
        return valid() && rwx && (rwx & 6) != 4;
    }
    constexpr bool is_non_leaf() const noexcept { return valid() && !(bits_ & Rwx); }
 
    /*识别非叶项，并检查额外允许的标志位(V/G/Rsw), 返回非叶项的PPN*/
    constexpr auto next_table_page() const noexcept -> std::optional<usize> {
        return is_non_leaf() && !(bits_ & ~(Ppn | Valid | Global | Rsw))
                   ? std::optional{usize((bits_ & Ppn) >> 10)}
                   : std::nullopt;
    }
    /*识别叶项，并检查额外允许的标志位(V/G/RWX/A/D/Rsw), 返回叶项的PPN*/
    constexpr auto leaf_page() const noexcept -> std::optional<usize> {
        return is_leaf() && !(bits_ & ~(Ppn | Valid | Perm | Global | Used | Rsw))
                   ? std::optional{usize((bits_ & Ppn) >> 10)}
                   : std::nullopt;
    }
    constexpr auto perms() const noexcept -> std::optional<PtPerm> {
        return leaf_page() ? std::optional{PtPerm((bits_ & Perm) >> 1)} : std::nullopt;
    }
    constexpr bool has_permissions(PtPerm perms) const noexcept {
        return leaf_page() && (bits_ & Perm) == (u64(perms) << 1);
    }
    constexpr auto with_global() const noexcept -> Pte { return Pte{bits_ | Global}; }
    constexpr auto with_permissions(PtPerm perms) const noexcept -> Pte {
        return Pte{(bits_ & ~Perm) | (u64(perms) << 1)};
    }
    constexpr auto with_usage(bool accessed, bool dirty) const noexcept -> Pte {
        return Pte{(bits_ & ~Used) | (accessed ? Accessed : 0) | (dirty ? Dirty : 0)};
    }

private:
    explicit constexpr Pte(u64 bits) noexcept : bits_(bits) {}
    /*为一个物理页框构建一个pte中的ppn号*/
    static constexpr auto encode(usize page) noexcept -> std::optional<u64> {
        return page <= (PhysicalPages - 1)
                   ? std::optional{u64(page) << 10}
                   : std::nullopt;
    }
    static constexpr u64 Valid = 1, // 页表项是否有效
                         Rwx = 14,  // 1~3 位，读、写、执行三个权限位
                         Perm = 30, // 1~4 位，读、写、执行、用户态访问权限位
                         Global = 32, // 第5位，全局映射标志，表示该映射存在于所有地址空间中
                         Accessed = 64, // 第6位，访问标志，这条映射是否被访问过
                         Dirty = 128, // 第7位，写入标志，“脏”表示页面被写过
                         Used = 192, // 第6，7位，将Accessed,Dirty一起选中
                         Rsw = 768, // 第8，9位，留给操作系统软件使用，硬件地址翻译忽略这两位
                         Ppn = (PhysicalPages - 1) << 10;
    u64 bits_{};
};

// 一张表 = 512 项 ptes = 512 * 8 bytes = 4K bytes
static_assert(sizeof(Pte) * Ptes == 4096);
} // namespace arch
