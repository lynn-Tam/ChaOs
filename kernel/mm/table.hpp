#pragma once

#include <array>
#include <expected>
#include <utility>
#include <libk/inplace_vector.hpp>
#include <span>
#include <mm/pmm.hpp>
#include <mm/types.hpp>
#include <pte.hpp>

namespace mm {
inline constexpr usize UserBegin = arch::PtUserBegin;
inline constexpr usize UserEnd = arch::PtUserEnd;
inline constexpr usize DirectBegin = arch::PtKernelBegin;
inline constexpr usize DirectSize = 128ULL * 1024 * 1024 * 1024;
inline constexpr usize DirectEnd = DirectBegin + DirectSize;
inline constexpr usize DynamicBegin = DirectEnd;
constexpr bool is_user(va_t a) noexcept { return a.raw() >= UserBegin && a.raw() < UserEnd; }
static_assert(UserBegin < UserEnd && DirectEnd > DirectBegin);
using arch::PtPerm;
enum class PtErr : u8 { BadAddr, BadPhys, NoMemory, Exists, Missing, Corrupt };

// 单个虚拟页的查询结果，以及它所属的叶子映射信息。
struct PtLeaf {
    mm::Page page; // query(va) 被查询虚拟页对应的物理页框。
    PtPerm perms; // 所属叶项映射所属权限
    usize pages{1}; // 所属叶子映射覆盖多少个 4 KiB 页
};
struct PageUsage {
    bool accessed{}, dirty{};
};
struct PtRemoved {
    PageUsage usage;
    // Ownership transfers to the caller's retirement batch, after shootdown.
    libk::inplace_vector<mm::OwnedPage, arch::PtLevels - 1> tables;
};

// Caller serializes tree changes. Hardware may concurrently update leaf A/D.
// User roots borrow the kernel's permanent upper branches.
class PageTable {
  public:
    enum class Kind : u8 { Kernel, User, Device };
    PageTable(const PageTable &) = delete;
    auto operator=(const PageTable &) -> PageTable & = delete;
    PageTable(PageTable &&) noexcept;
    auto operator=(PageTable &&) -> PageTable & = delete;
    static auto create(mm::Pmm &, Kind, const PageTable *kernel = nullptr) noexcept
        -> std::expected<PageTable, PtErr>;
    auto kind() const noexcept -> Kind { return kind_; }
    explicit operator bool() const noexcept { return bool(tables_); }
    auto page() const noexcept -> mm::Page {
        libk_assert(*this);
        return root_;
    }
    auto cpu_root() const noexcept -> usize;
    auto page_count() const noexcept -> usize { return tables_.page_count(); }
    // The caller has stopped every hardware user; transfer terminal storage
    // without walking the tree so its owner can retire a finite batch.
    auto release() noexcept -> mm::PageGroup { return std::move(tables_); }

    // 按虚拟页号严格递增纳入待映射页，统计缺少的页表页，避免共享分支重复计数。
    // 调用方须保证统计期间页表结构稳定，并在使用统计结果前保持相关条件不变。
    class Count {
      public:
        // 纳入一个虚拟页；leaf_level 指定叶子层级，默认 0 为 4 KiB 映射。
        // 地址未严格递增或 walk() 失败时返回 false。
        bool include(mm::VPage, int leaf_level = 0) noexcept;
        // 累计需要新增的页表页数，不含被映射的数据页。
        auto pages() const noexcept -> usize { return pages_; }

      private:
        friend class PageTable;
        explicit Count(const PageTable &table) noexcept : table_(&table) {}
        const PageTable *table_; // 查询已有页表结构，不持有其所有权
        usize previous_{~usize{}};  // 上次纳入的虚拟页号；全 1 表示尚未开始
        usize pages_{}; // 已累计的新增页表页数
    };
    auto make_table_counter() const noexcept -> Count { return Count{*this}; }
    static auto user_perms(mm::Perms) noexcept -> std::optional<PtPerm>;
    // No allocation in commit: consumes only missing tables from the reserve.
    auto map(mm::VPage, mm::Page, PtPerm, mm::PageGroup &) noexcept -> std::expected<void, PtErr>;
    auto query(mm::VPage) const noexcept -> std::expected<PtLeaf, PtErr>;
    auto usage(mm::VPage) const noexcept -> std::expected<PageUsage, PtErr>;
    auto clear_usage(mm::VPage) noexcept -> std::expected<PageUsage, PtErr>;
    auto touch(mm::VPage, Perm) noexcept -> std::expected<bool, PtErr>;
    auto protect(mm::VPage, PtPerm) noexcept -> std::expected<PageUsage, PtErr>;
    auto replace(mm::VPage, mm::Page, PtPerm) noexcept -> std::expected<PageUsage, PtErr>;
    auto unmap(mm::VPage) noexcept -> std::expected<PtRemoved, PtErr>;

    /*
     * first：虚拟起始页。
     * n：映射多少页。
     * next：每次调用提供一个目标物理页框号。
     * perms：这批映射的权限。
     * next 是调用方提供的可调用对象，例如 lambda。它提供的是 Page，不向 PageTable 转交数据页的所有权。
     */
    // 为原先未映射的范围批量建立映射。
    // 全部成功前，调用方不得让使用者访问该范围，并须排除冲突的页表修改。
    // 失败时撤销本次已建立的映射，回收拆下的空页表。
    template<class Source>
    auto map(mm::VPage first, usize n, Source next, PtPerm perms) noexcept
        -> std::expected<void, PtErr> {
        if (!n || !first.checked_add(n - 1)) return std::unexpected(PtErr::BadAddr);
        /*先判断要批量映射这段内存需要多少页表页，把内存不足挡在修改页表之前，*/
        auto plan = make_table_counter();
        for (usize i = 0; i < n; ++i)
            if (!plan.include(*first.checked_add(i))) return std::unexpected(PtErr::BadAddr);
        auto reserve = tables_.owner().group();
        if (!reserve.grow(plan.pages())) return std::unexpected(PtErr::NoMemory);
        // 按照批量映射数量逐个映射
        for (usize i = 0; i < n; ++i) {
            auto added = map(*first.checked_add(i), next(), perms, reserve);
            //满足安全回收前提的构建失败回滚，只撤销本次已经完成的部分。
            if (!added) {
                while (i) { 
                    auto removed = unmap(*first.checked_add(--i)); 
                    libk_assert(removed); 
                    // 撤销映射unmap返还的ownedpage在离开作用域时析构，完成页资源释放
                }
                return added;
            }
        }
        return {};
    }
    // Permanent direct map construction. On failure the unpublished tree is discarded.
    auto map_direct(mm::va_t, mm::Pages) noexcept -> std::expected<void, PtErr>;
    auto map(mm::va_t va, mm::Pages pages, PtPerm perms) noexcept -> std::expected<void, PtErr> {
        auto first = mm::VPage::from_base(va);
        if (!first || !pages.valid()) return std::unexpected(PtErr::BadAddr);
        usize i{};
        return map(*first, pages.page_count(), [&] { return *pages.base().checked_add(i++); }, perms);
    }

  private:
    PageTable(mm::Page root, mm::PageGroup &&tables, Kind kind) noexcept
        : root_(root), tables_(std::move(tables)), kind_(kind) {}
    // 一次页表查找的路径与结果；数组按层级索引，仅已访问层有效。
    struct Walk {
        // 各层页表所在的物理页框
        std::array<mm::Page, arch::PtLevels> pages{}; 
        // 各层选中的 PTE 地址
        std::array<arch::Pte *, arch::PtLevels> entries{};
        // 首个无效 PTE 所在层；-1 表示找到叶子项
        int missing{-1};
        // 叶子项所在层，仅 missing == -1 时有效
        int level{};
    };
    auto map_level(mm::VPage, mm::Page, PtPerm, mm::PageGroup&, int) noexcept -> std::expected<void, PtErr>;
    auto walk(mm::VPage) const noexcept -> std::expected<Walk, PtErr>;
    auto leaf(mm::VPage) const noexcept -> std::expected<arch::Pte *, PtErr>;
    auto table(mm::Page) const noexcept -> arch::Pte *;
    auto encode(mm::Page, PtPerm) const noexcept -> std::expected<arch::Pte, PtErr>;
    mm::Page root_; // 根页表所在的物理页框号
    mm::PageGroup tables_; //当前对象持有的所有页表页
    Kind kind_; // Kernel、User 或 Device，用于选择相应策略
};


} // namespace mm
