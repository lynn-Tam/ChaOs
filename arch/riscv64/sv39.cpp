#include <mm/table.hpp>
#include <new>

namespace mm {
using arch::Pte;
static bool addr_is_kernel(VPage va) noexcept {
    return va.base().raw() >= arch::PtKernelBegin;
}

static auto decode(Pte pte, VPage va, int level) noexcept -> PtLeaf {
    const auto page = pte.leaf_page();
    const auto perms = pte.perms();
    libk_assert(page && perms);
    const usize pages = usize{1} << (arch::PtBits * level);
    return {Page{*page + (va.raw() & (pages - 1))}, *perms, pages};
}

PageTable::PageTable(PageTable &&other) noexcept
    : root_(std::exchange(other.root_, mm::Page{~usize{}})), tables_(std::move(other.tables_)),
      kind_(other.kind_) {}

/*根据物理页框号，取得这张页在内核直接映射区中的虚拟地址，并以 Pte* 返回 */
auto PageTable::table(mm::Page page) const noexcept -> Pte * {
    return reinterpret_cast<Pte *>(const_cast<byte *>(tables_.bytes(page)));
}

/* 创建页表
 * pmm: 物理内存管理实例
 * kind: 页表类型（kernel,user,device）
 * (*kernel): 如果创建用户页表，需要传入内核页表
 */
auto PageTable::create(mm::Pmm &pmm, Kind kind, const PageTable *kernel) noexcept
    -> std::expected<PageTable, PtErr> {
    /* 创建用户页表时必须传入 kernel；创建其他类型页表时，必须不传入 kernel
     * 理由是：创建用户页表的时候，把内核根页表的后半部分——第 256～511 项——复制到自己的根页表里
     */
    libk_assert((kind == Kind::User) == (kernel != nullptr));
    
    /* 如果传入了 kernel，它必须确实是内核类型的页表，并且与新页表使用同一个 PMM 实例
     * 这是因为新用户页表随后会共享该内核页表的下级页表，这些页表资源处于同一个 PMM 的管理体系中，避免混用不同分配器管理的资源 
     */
    libk_assert(!kernel || (kernel->kind_ == Kind::Kernel && &kernel->tables_.owner() == &pmm));
    
    /*创建管理页表页的 页组管理器*/
    auto pages = pmm.group();
    // 分配根页表
    auto root = pages.allocate();
    
    if (!root) // 若分配失败
        return std::unexpected(PtErr::NoMemory);
    // 借助构造函数检查根页框号是否能够编码44位ppn，仅作检查用
    if (!Pte::non_leaf(root->raw()))
        return std::unexpected(PtErr::BadPhys);
    //构建页表实例 pt
    PageTable pt{*root, std::move(pages), kind};
    // placement new 在根页处(root地址) 建立Pte[512] 数组，取得首指针 entries
    auto *entries = ::new (pt.table(*root)) Pte[arch::Ptes]{};
    
    /* 初始化根页表中对应内核高地址区域的条目
     * 从地址区域高半区(内核高半区)循环
     */ 
    for (usize i = arch::Ptes / 2; kind != Kind::Device && i < arch::Ptes; ++i) {
        // 创建User页表，借用已经建立的内核分支，将内核分支高半区地址映射复制到User页表位置
        // 持有自己的根页及自有用户分支，不持有借用的内核分支
        // User PageTable 销毁时，只归还自己持有的页表页,不会把内核共享的 L1 页释放掉
        if (kind == Kind::User) {
            const auto entry = kernel->table(kernel->root_)[i].load();
            libk_assert(entry.next_table_page());
            entries[i].store(entry);
        } else { // 创建Kernel页表
            // 分配一页，作为当前根条目root[i]指向的 L1 页表
            auto branch = pt.tables_.allocate();
            if (!branch)
                return std::unexpected(PtErr::NoMemory);
            // 构造指向该L1页框的非叶项
            auto pte = Pte::non_leaf(branch->raw());
            if (!pte)
                return std::unexpected(PtErr::BadPhys);
            //在该L1框下初始化Pte数组
            ::new (pt.table(*branch)) Pte[arch::Ptes]{};
            // 写入根条目root[i] = pte, 并且设置为全局映射
            entries[i].store(pte->with_global());
        }
    }
    // 如果kind == Device，返回独立空根页，跳过上述高半初始化
    return pt;
}

auto PageTable::cpu_root() const noexcept -> usize {
    libk_assert(*this && kind_ != Kind::Device);
    return arch::pt_token(root_.raw());
}

/* 根据虚拟页号，从根页表开始逐层选中 PTE，
 * 把经过的位置记入 Walk，直到找到叶子项，或者发现某一级尚未建立。
 * 返回页表遍历的记录
 */
auto PageTable::walk(mm::VPage va) const noexcept -> std::expected<Walk, PtErr> {
    const usize addr = va.base().raw();
    // 检查输入地址:Device 类型检查 IOVA 上界；
    // 其他类型检查 Sv39 地址格式，
    // 其中 User 类型还必须位于用户地址范围内。
    if (kind_ == Kind::Device ? addr >= arch::IoEnd
        : !arch::pt_canonical(addr) || (kind_ == Kind::User && !mm::is_user(va.base())))
        return std::unexpected(PtErr::BadAddr);
    
    Walk w{};
    auto page = root_;
    
    /* 逻辑：
       从 L2 根页表开始
          ↓
       确认当前页表页属于本对象
          ↓
       根据虚拟地址，选中本级 PTE，并记录位置
          ↓
       读取这条 PTE
               ├─ 无效项 → 记录缺失层级，停止
               ├─ 叶子项 → 检查并记录叶子层级，停止
               └─ 非叶子项 → 找到下一张页表，继续向下
     */
    for (int level = arch::PtLevels - 1; level >= 0; --level) {
        // A malformed branch must never redirect a CPU edit into another owner's frame.
        if (!tables_.contains(page))
            return std::unexpected(PtErr::Corrupt);
        w.pages[level] = page;
        /* 把当前页表页转换为可访问的 PTE 数组，算出本层索引，然后保存所选 PTE 的地址*/
        /* 根据sv39规则 ，虚拟页号包含 3 个 9bit 索引 
         * ┌─────────────┬─────────────┬─────────────┐
           │ L2 索引9位   │ L1 索引9位  │ L0 索引9位   │
           └─────────────┴─────────────┴─────────────┘
        */
        w.entries[level] = &table(page)[(va.raw() >> (arch::PtBits * level)) & (arch::Ptes - 1)];
        // 读取当前pte的值
        const auto entry = w.entries[level]->load();
        // 第一种pte：若当前表选中的这项 PTE 无效，说明映射缺失
        if (!entry.valid()) {
            /*选中的这一项没有有效映射*/
            w.missing = level;
            break;
        }
        // 第二种pte: 若当前选中的 PTE 是叶子项，说明已经找到目标映射
        if (entry.is_leaf()) {
            const auto physical = entry.leaf_page();
            
            /*(*physical & ((usize{1} << (arch::PtBits * level)) - 1)) -> 检查大页对齐
             * 叶子不一定出现在 L0：
             * | 叶子所在层 | 映射大小  | 物理页框号的要求 |
             * | L0        | 4 KiB    | 不额外限制低位   |
             * | L1        | 2 MiB    | 低 9 位必须为零  |
             * | L2        | 1 GiB    | 低 18 位必须为零 |
             */
            if (!physical || (*physical & ((usize{1} << (arch::PtBits * level)) - 1)))
                return std::unexpected(PtErr::Corrupt);
            w.level = level;
            break;
        }
        // 第三种pte：既有效，又不是叶子，就必须是一条合法的下级页表链接，普通迭代
        const auto next = entry.next_table_page();
        /*如果声称还继续有下一级页表，当前level绝对不可能是L0*/
        if (!level || !next) return std::unexpected(PtErr::Corrupt);
        page = Page{*next};
    }
    return w;
}

bool PageTable::Count::include(mm::VPage va, int leaf_level) noexcept {
    // previous != ~usize{} 意思是Count已经正在进行统计
    // 判断输入va必须严格递增
    if (previous_ != ~usize{} && va.raw() <= previous_)
        return false;
    //查询现有页表，找到缺口
    const auto w = table_->walk(va);
    if (!w)
        return false;

    // 对需要补建的下级页表，检查是否已经计入需求，核心判断比较的是“路径前缀”
    for (int level = w->missing; level > leaf_level; --level){
        // 右移保留完整上层索引：level=2 留下 L2，level=1 留下 L2+L1，而非单独 L1。
        // 相同前缀共享同一张下级页表；输入严格递增，因此只需与上一个虚拟页比较。
        // 首次统计或前缀不同，才新增一张下级页表的需求，避免重复计数。
        if (previous_ == ~usize{} ||
            (previous_ >> (arch::PtBits * level)) != (va.raw() >> (arch::PtBits * level))){
            ++pages_;
        }
    }
    previous_ = va.raw();
    return true;
}

auto PageTable::encode(mm::Page page, PtPerm perms) const noexcept -> std::expected<Pte, PtErr> {
    auto pte = Pte::leaf(page.raw(), perms, kind_ != Kind::User);
    return pte ? std::expected<Pte, PtErr>{*pte} : std::unexpected(PtErr::BadPhys);
}

/*建立页表映射: va->pa, 默认建立4K映射，如果中间缺少页表，就先补齐. */
/* va: 要建立映射的虚拟页. 
 * page: 已经存在的目标物理页.
 * perms: 这条映射的权限.
 * reserve: 提前准备好的备用页表页.
 */
auto PageTable::map(mm::VPage va, mm::Page page, PtPerm perms, mm::PageGroup &reserve) noexcept
    -> std::expected<void, PtErr> {
    /*最后的 0 表示：在 L0 建立叶子项，也就是普通的 4 KiB 映射*/
    return map_level(va, page, perms, reserve, 0);
}

auto PageTable::map_level(VPage va, Page page, PtPerm perms, PageGroup& reserve, int leaf_level) noexcept
    -> std::expected<void, PtErr> {
    const auto mask = (usize{1} << (arch::PtBits * leaf_level)) - 1;
    if ((va.raw() | page.raw()) & mask) return std::unexpected(PtErr::BadAddr);
    
    //准备好一条指向目标物理页的pte项
    const auto entry = encode(page, perms);
    if (!entry)
        return std::unexpected(entry.error());
    
    const auto walked = walk(va);
    if (!walked)
        return std::unexpected(walked.error());
    const auto &w = *walked;
    if (w.missing < leaf_level)
        return std::unexpected(PtErr::Exists);
    if (reserve.page_count() < usize(w.missing - leaf_level))
        return std::unexpected(PtErr::NoMemory);
    libk_assert(&reserve.owner() == &tables_.owner());
    
    // 新页表页，如果页表构造失败，负责尚未接入时的回退释放
    std::array<mm::OwnedPage, arch::PtLevels - 1> fresh{};
    // 一条准备保存的 PTE
    auto link = *entry;
    /* 从叶子层向上补齐缺失的页表(L0->无效 PTE 所在的层)，新表页暂由 fresh 持有。
     * 构造期间不修改原树；全部成功后，再将新表页转交 tables_，
     * 最后向原树的缺失项写入 link，接入完整分支。
     * 若构造失败，fresh 中的 OwnedPage 自动归还临时页，原树保持不变*/
    for (int level = leaf_level; level < w.missing; ++level) {
        // 从预备页组中取出一张分配好的页(L0页-L1页)
        fresh[level] = std::move(*reserve.take());
        // 构造一条指向这张新表的非叶项, 这个非叶项交给更上层的页表
        auto parent = Pte::non_leaf(fresh[level].page().raw());
        if (!parent)
            return std::unexpected(PtErr::BadPhys);
        // 初始化这张新分配好的页表页
        auto *entries = ::new (fresh[level].bytes()) Pte[arch::Ptes]{};
        // 在当前页表项对应的位置（根据虚拟地址计算）写入pte
        entries[(va.raw() >> (arch::PtBits * level)) & (arch::Ptes - 1)].store(link);
        // 更新pte，parent就是当前页表页编码的pte，供上级页表储存
        link = *parent;
    }
    /* 接管页所有权，再把新分支挂入原来的树*/
    for (int level = leaf_level; level < w.missing; ++level)
        libk_assert(tables_.attach(std::move(fresh[level])));
    // 向之前找到的缺口写入最终的 link
    w.entries[w.missing]->store(link);
    return {};
}

auto PageTable::map_direct(va_t address, Pages pages) noexcept -> std::expected<void, PtErr> {
    const auto first = VPage::from_base(address);
    if (kind_ != Kind::Kernel || !first || !pages.valid()
        || address.raw() < DirectBegin || address.raw() >= DirectEnd
        || pages.byte_size() > DirectEnd - address.raw()) return std::unexpected(PtErr::BadAddr);
    constexpr usize large = usize{1} << arch::PtBits;
    auto reserve = tables_.owner().group();
    for (usize i = 0; i < pages.page_count();) {
        const auto va = *first->checked_add(i);
        const auto pa = *pages.base().checked_add(i);
        const int level = !((va.raw() | pa.raw()) & (large - 1)) && pages.page_count() - i >= large ? 1 : 0;
        auto plan = make_table_counter();
        if (!plan.include(va, level)) return std::unexpected(PtErr::BadAddr);
        if (!reserve.grow(plan.pages())) return std::unexpected(PtErr::NoMemory);
        auto result = map_level(va, pa, PtPerm::Rw, reserve, level);
        if (!result) return result;
        i += level ? large : 1;
    }
    return {};
}

auto PageTable::leaf(mm::VPage va) const noexcept -> std::expected<Pte *, PtErr> {
    const auto w = walk(va);
    if (!w)
        return std::unexpected(w.error());
    if (w->missing >= 0)
        return std::unexpected(PtErr::Missing);
    if (w->level) return std::unexpected(PtErr::BadAddr);
    return w->entries[0];
}

/*根据虚拟页，返回这个虚拟页映射到的物理页、权限和映射大小*/
auto PageTable::query(mm::VPage va) const noexcept -> std::expected<PtLeaf, PtErr> {
    /* 整个函数只有三条路径：
     * walk 检查出地址或结构错误 → 原样返回错误
     * walk 找到无效项          → 返回 Missing
     * walk 找到叶项            → 解码并返回映射信息
     */
    const auto w = walk(va);
    if (!w) return std::unexpected(w.error());
    if (w->missing >= 0) return std::unexpected(PtErr::Missing);
    return decode(w->entries[w->level]->load(), va, w->level);
}

auto PageTable::usage(mm::VPage va) const noexcept -> std::expected<PageUsage, PtErr> {
    const auto entry = leaf(va);
    if (!entry)
        return std::unexpected(entry.error());
    const auto pte = (*entry)->load();
    return PageUsage{pte.accessed(), pte.dirty()};
}

auto PageTable::touch(mm::VPage va, Perm mode) noexcept -> std::expected<bool, PtErr> {
    const auto entry = leaf(va);
    if (!entry) return std::unexpected(entry.error());
    const auto pte = (*entry)->load();
    if (!(static_cast<u8>(*pte.perms()) & static_cast<u8>(mode)))
        return std::unexpected(PtErr::BadAddr);
    if (pte.accessed() && (mode != Perm::Write || pte.dirty())) return false;
    (*entry)->update([&](Pte p) { return p.with_usage(true, p.dirty() || mode == Perm::Write); });
    return true;
}

auto PageTable::clear_usage(mm::VPage va) noexcept -> std::expected<PageUsage, PtErr> {
    const auto entry = leaf(va);
    if (!entry)
        return std::unexpected(entry.error());
    const auto pte = (*entry)->update([](Pte p) noexcept { return p.with_usage(false, false); });
    return PageUsage{pte.accessed(), pte.dirty()};
}

auto PageTable::protect(mm::VPage va, PtPerm perms) noexcept -> std::expected<PageUsage, PtErr> {
    const auto entry = leaf(va);
    if (!entry)
        return std::unexpected(entry.error());
    const auto old = (*entry)->update([&](Pte p) noexcept { return p.with_permissions(perms); });
    return PageUsage{old.accessed(), old.dirty()};
}

auto PageTable::replace(mm::VPage va, mm::Page page, PtPerm perms) noexcept
    -> std::expected<PageUsage, PtErr> {
    const auto pte = encode(page, perms);
    if (!pte)
        return std::unexpected(pte.error());
    const auto entry = leaf(va);
    if (!entry)
        return std::unexpected(entry.error());
    const auto old = (*entry)->exchange(*pte);
    return PageUsage{old.accessed(), old.dirty()};
}

/*删除指定虚拟页框对应的页表映射，仅支持4k小页映射的撤销*/
auto PageTable::unmap(mm::VPage va) noexcept -> std::expected<PtRemoved, PtErr> {
    //先找到对应的叶项
    const auto walked = walk(va);
    if (!walked)
        return std::unexpected(walked.error());
    
    const auto &w = *walked;
    //检查映射是否存在
    if (w.missing >= 0)
        return std::unexpected(PtErr::Missing);
    // // 仅支持取消 L0 的 4 KiB 映射；上层大页需要先拆分
    if (w.level) 
        return std::unexpected(PtErr::BadAddr);

    const auto old = w.entries[0]->exchange(Pte{});
    PtRemoved result{{old.accessed(), old.dirty()}, {}};

    /*删除一个 4 KiB 映射后，从下往上检查，顺便拆下已经空了的页表。*/
    for (int level = 0; level < arch::PtLevels - 1; ++level) {
        // 内核高地址部分的这些 L1 分支要永久保留，因为用户根页表会借用它们。
        // 纠正一个偏差：当用户页表试图撤销高地址空间的时候，会在walk()就报错，因用户进程空间不能直接操作高地址空间的页表操作
        if (kind_ == Kind::Kernel && level == arch::PtLevels - 2 && addr_is_kernel(va))
            break;
        //当前这一级的页表页-> entries
        const auto *entries = table(w.pages[level]);
        // 判断当前页表页是否为空:逐个判断页表页中每一项的pte是否有效，若有有效则退出
        bool empty = true;
        for (usize i = 0; i < arch::Ptes && empty; ++i)
            empty = !entries[i].load().valid();
        if (!empty)
            break;
        // 若发现当前level页表页确实为空: 将上级页表页对应的pte位置设为无效，这样就断了上级页表页和本级的映射
        w.entries[level + 1]->store(Pte{});
        // 然后归还当前level页表页
        auto owned = tables_.detach(w.pages[level]);
        // 将返还的页表页作为结果返回，等待后续统一的资源释放
        libk_assert(owned && result.tables.try_push_back(std::move(*owned)));
    }
    return result;
}

auto PageTable::user_perms(mm::Perms perms) noexcept -> std::optional<PtPerm> {
    if (!mm::valid_perms(perms) ||
        (perms.contains(mm::Perm::Write) && perms.contains(mm::Perm::Execute)))
        return std::nullopt;
    if (perms.contains(mm::Perm::Write))
        return PtPerm::UserRw;
    if (perms.contains(mm::Perm::Execute))
        return perms.contains(mm::Perm::Read) ? PtPerm::UserRx : PtPerm::UserX;
    return perms.contains(mm::Perm::Read) ? std::optional{PtPerm::UserRo} : std::nullopt;
}

} // namespace mm
