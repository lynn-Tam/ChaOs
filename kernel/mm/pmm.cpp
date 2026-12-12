#include <algorithm>
#include <expected>
#include <mm/pmm.hpp>
#include <optional>

#include <libk/types.hpp>
#include <libk/assert.hpp>
#include <libk/checked_arithmetic.hpp>
#include <libk/memory.hpp>
#include <sync.hpp>
#include <utility>

namespace mm {

auto normalize(RegionList& input) noexcept -> std::expected<void, PmmInitError> {
    RegionList out;         /*新的输出清单*/
    std::optional<Page> at; /*当前处理到的页框位置*/
    bool has_ram = false;   /*记录输入中是否至少有一个Ram区域*/

    /*
     *循环检查区域是否有效，并找出最小起始位置.
     *并检查输入区域内是否有Ram区域，如果没有返回错误
     */
    for (const auto& r : input) {
        if (!r.valid())
            return std::unexpected(PmmInitError::InvalidRegion);
        if (!at || r.range.base() < *at)
            at = r.range.base();
        has_ram |= r.kind == Region::Kind::Ram;
    }
    if (!has_ram)
        return std::unexpected(PmmInitError::NoRam);

    auto rank = [](Region::Kind k) {
        return k == Region::Kind::Kernel     ? 3
               : k == Region::Kind::Firmware ? 2
               : k == Region::Kind::Boot     ? 1
                                             : 0;
    };

    /*
     * at: 页框游标，本轮处理的页起始位置，为空时结束循环
     * next: at 右边最近的区域边界；每轮开始时为空
     * ram: 有多少个Ram输入区域覆盖at
     * mmio: 有多少个mmio输入区域覆盖at
     * owned: 是否有Boot 或 Kernel区域覆盖 at
     * kind: 本轮最终选中的区域类别
     */
    while (at) {
        /*每轮重新初始化的计算变量*/
        std::optional<Page> next;
        unsigned ram = 0, mmio = 0;
        bool owned = false;
        auto kind = Region::Kind::Ram;

        /*遍历输入: 同时寻找边界，统计覆盖关系*/
        for (const auto& r : input) {

            /* 对每次取出的一个区域 r, 用它的起点和终点寻找next */
            for (auto p : {r.range.base(), *r.range.limit()})
                /* at < p < next, 则p为最近的next:
                 * [0,100] [20,30]
                 * 首轮：at = 0, next = 100
                 * 次轮: at = 0，next = 20
                 * 且如果首轮候选next没有值就先用p*/
                if (*at < p && (!next || p < *next))
                    next = p;

            if (!r.range.contains(*at))
                continue;

            ram += r.kind == Region::Kind::Ram;
            mmio += r.kind == Region::Kind::Mmio;
            owned |= r.kind == Region::Kind::Boot || r.kind == Region::Kind::Kernel;
            if (rank(r.kind) > rank(kind))
                kind = r.kind;
        }

        /*报错条件：
         * 多个ram区域重叠 或
         * 多个mmio区域重叠 或
         * mmio && (ram || owned)：Mmio 与 RAM 或内核占用区域重叠
         */
        if (ram > 1 || mmio > 1 || (mmio && (ram || owned)))
            return std::unexpected(PmmInitError::OverlappingRegions);

        /*报错条件：如果内核占用区不是在ram区域之内的话，报错*/
        if (owned && !ram)
            return std::unexpected(PmmInitError::InvalidRegion);

        /*
         * next：必须存在下一个边界，否则无法构成一个完整的区间。
         * ram || mmio：当前区间必须至少有一个 Ram 或 Mmio 区域覆盖(内存空洞的区域无效，则跳过)。
         */
        if (next && (ram || mmio)) {

            /* 由于ram优先级 = mmio优先级，因此如果at处于mmio区域时，kind单独赋值为mmio */
            if (mmio)
                kind = Region::Kind::Mmio;

            /*计算页框数*/
            const auto n = next->raw() - at->raw();

            /* 合并相同区域类型的区域，无法合并就创建新区域
             * Boot区域可能具有不同的生命周期，保留各自的边界，以便后续进行回收。
             * */
            // 合并条件：out已经存在区域；当前区域不是Boot; 两个区域类别相同；
            // 上一个区域的右边界等于当前区域的左边界
            if (!out.empty() && kind != Region::Kind::Boot && out.back().kind == kind &&
                *out.back().range.limit() == *at) {
                auto& r = out.back().range;
                r = Pages{r.base(), r.page_count() + n};
            } else if (!out.try_emplace_back(Region{Pages{*at, n}, kind})) {
                return std::unexpected(PmmInitError::MetadataOverflow);
            }
        }
        // 更新at, 直到最后一轮无法找出下一个next，next为nullopt
        at = next;
    }
    input = std::move(out);
    return {};
}

OwnedPage::OwnedPage(Pmm& owner, Page page, uint32_t generation) noexcept
    : h_(Data{&owner, page, generation}) {}

void OwnedPage::Drop::operator()(Data& d) const noexcept {
    d.owner->release(d.page, d.gen);
}

OwnedPage::operator bool() const noexcept {
    return static_cast<bool>(h_);
}

auto OwnedPage::page() const noexcept -> Page {
    libk_assert(h_);
    return h_.get().page;
}

auto OwnedPage::bytes() noexcept -> byte* {
    libk_assert(h_);
    return h_.get().owner->bytes(h_.get().page);
}

auto OwnedPage::bytes() const noexcept -> const byte* {
    libk_assert(h_);
    return h_.get().owner->bytes(h_.get().page);
}

void OwnedPage::disarm() noexcept {
    static_cast<void>(h_.release());
}

PageGroup::PageGroup(Pmm& owner, usize id) noexcept : owner_(&owner), id_(id) {}

PageGroup::PageGroup(PageGroup&& other) noexcept
    : owner_(other.owner_), head_(other.head_), page_count_(other.page_count_), id_(other.id_) {
    other.disarm();
}

auto PageGroup::operator=(PageGroup&& other) noexcept -> PageGroup& {

    if (this != &other) {
        reset();
        owner_.reset(other.owner_.get());
        head_ = other.head_;
        page_count_ = other.page_count_;
        id_ = other.id_;
        other.disarm();
    }
    return *this;
}

PageGroup::~PageGroup() noexcept {
    reset();
}

PageGroup::operator bool() const noexcept {
    return static_cast<bool>(owner_);
}

auto PageGroup::page_count() const noexcept -> size_t {
    return page_count_;
}

auto PageGroup::owner() const noexcept -> Pmm& {
    libk_assert(owner_);
    return *owner_;
}

auto PageGroup::contains(Page page) const noexcept -> bool {
    return owner_ && owner_->group_contains(*this, page);
}

auto PageGroup::bytes(Page page) noexcept -> byte* {
    libk_assert(owner_);
    return owner_->bytes(page);
}

auto PageGroup::bytes(Page page) const noexcept -> const byte* {
    libk_assert(owner_);
    return owner_->bytes(page);
}

auto PageGroup::reset() noexcept -> void {
    if (owner_) {
        owner_->release(*this);
    }
}

auto PageGroup::disarm() noexcept -> void {
    owner_.reset();
    head_ = Pmm::Nil;
    page_count_ = 0;
    id_ = Pmm::Nil;
}

auto PageGroup::allocate() noexcept -> Pmm::GroupAllocateResult {
    libk_assert(owner_);
    return owner_->allocate_page_into(*this);
}

void PageGroup::append(PageGroup&& src) noexcept {
    libk_assert(owner_ && src.owner_.get() == owner_.get() && &src != this);
    owner_->append(*this, src);
}

auto PageGroup::grow(size_t n) noexcept -> bool {
    return owner().grow(*this, n);
}

auto PageGroup::detach(Page page) noexcept -> std::optional<OwnedPage> {
    libk_assert(owner_);
    return owner_->detach_page(*this, page);
}

auto PageGroup::take() noexcept -> std::optional<OwnedPage> {
    libk_assert(owner_);
    return owner_->detach_group_head(*this);
}

auto PageGroup::attach(OwnedPage&& page) noexcept -> bool {
    libk_assert(owner_);
    return owner_->attach_page(*this, page);
}

void BootPages::Drop::operator()(Data& d) const noexcept {
    d.owner->cancel(d.id);
}

auto BootPages::range() const noexcept -> Pages {
    libk_assert(h_);
    return h_.get().owner->boot_range(h_.get().id);
}

/* 构造 Pmm 对象
 * storage: pmm对象存储空间，延迟构造
 * memory_map: 物理内存区域清单(normalized)
 * direct_map: 物理内存和虚拟地址之间的直接映射范围
 * */
auto Pmm::initialize_in(libk::manual_lifetime<Pmm>& storage, RegionList&& memory_map,
                        DirectMap direct_map) noexcept -> InitializationResult {
    Pmm& memory = storage.emplace(ConstructionKey{}, std::move(memory_map), direct_map);
    auto result = memory.initialize();

    if (result) {
        return {};
    }
    const PmmInitError error = result.error();
    storage.reset();
    return std::unexpected(error);
}

auto Pmm::initialize() noexcept -> InitializationResult {

    /*检查内存区域是否为空*/
    if (memory_.empty()) {
        return std::unexpected(PmmInitError::EmptyMemoryMap);
    }
    /*检查内存区域是否合法*/
    for (const auto& region : memory_) {
        if (!region.valid()) {
            return std::unexpected(PmmInitError::InvalidRegion);
        }
    }

    /*按照内存区域的起始页框大小进行排序*/
    std::ranges::sort(memory_, {}, [](const Region& r) { return r.range.base(); });
    /*对排序过后的内存区域检查是否有重叠部分，属合法性检测*/
    for (size_t index = 1; index < memory_.size(); ++index) {
        if (memory_[index - 1].range.intersects(memory_[index].range)) {
            return std::unexpected(PmmInitError::OverlappingRegions);
        }
    }

    bool has_available_ram = false;

    for (const auto& region : memory_) {

        /*建立Boot内存保留记录*/
        if (region.kind == Region::Kind::Boot) {
            libk_assert(reservations_.try_emplace_back(ReservationRecord{.range = region.range}));
        }

        /* 筛选属于Ram的区域，非mmio都属Ram */
        if (!region.is_ram()) {
            continue;
        }
        /*检查是否存在可用RAM:
         * normalize()中将 RAM 按照用途划分成kernel/ram/boot, Region::Kind::Ram属于可用可分配ram
         * */
        has_available_ram = has_available_ram || region.kind == Region::Kind::Ram;

        /*构建 Arena,将物理地址连续的 RAM 区域组织起来*/
        if (!arenas_.empty()) {
            /*取出arenas_末尾的元素 -> arenas_.back()*/
            Arena& last = arenas_[arenas_.size() - 1];
            const auto end = last.range.limit();

            /*如果last arena 和 遍历的region两个区域首尾相接*/
            if (end && *end == region.range.base()) {
                // 合并连续区域
                const auto pages =
                    libk::checked_add(last.range.page_count(), region.range.page_count());
                if (!pages.has_value()) {
                    return std::unexpected(PmmInitError::MetadataOverflow);
                }
                last.range = Pages{last.range.base(), pages.value()};
                continue;
            }
        }
        /*如果last arena 和遍历到的region不是连续的，创建新的arena*/
        libk_assert(arenas_.try_emplace_back(Arena{.range = region.range}));
    }

    if (!has_available_ram) {
        return std::unexpected(PmmInitError::NoRam);
    }

    /*
     * 检查映射窗口是否合法，物理内存是否全部位于映射窗口内
     */
    const auto end = direct_map_.pa.checked_add(direct_map_.size);
    if (!direct_map_.size || !direct_map_.va.valid() || !end || !direct_map_.va.checked_add(direct_map_.size))
        return std::unexpected(PmmInitError::OutsideDirectMap);
    for (auto r : ram())
        if (r.base().base() < direct_map_.pa || r.limit()->base() > *end)
            return std::unexpected(PmmInitError::OutsideDirectMap);

    /*
     * 为每个 Arena 寻找存放页描述符的物理内存空间
     */
    for (auto& arena : arenas_) {
        /*计算描述符所需的字节数*/
        const auto bytes = libk::checked_multiply(arena.range.page_count(), sizeof(Desc));

        /*描述符所需的字节数向上对齐到PAGE_SIZE*/
        const auto rounded =
            bytes.has_value() ? libk::checked_align_up(bytes.value(), page_size) : std::nullopt;

        if (!bytes.has_value() || !rounded.has_value()) {
            return std::unexpected(PmmInitError::MetadataOverflow);
        }

        /*计算最终需要多少个页框*/
        const size_t required_pages = rounded.value() / page_size;

        /*
         * 从可用 RAM 区域的起始位置划出空间存放元数据。
         * 这些空间的占用情况由页描述符记录，无需修改原始内存清单中的区域范围。
         */
        for (const auto& region : memory_) {
            if (region.kind != Region::Kind::Ram)
                continue;
            auto first = region.range.base();
            const auto end = *region.range.limit();

            // 当前 RAM 区域可能已被其他 Arena 用于存放描述符。
            // 遍历所有 Arena，跳过已占用的空间，将 first 推进到
            // 当前 RAM 区域中尚未被元数据占用的起始位置。
            for (const auto& used : arenas_) {
                // 检查该 Arena 是否已分配描述符存储空间，
                // 且该空间是否位于当前候选 RAM 区域内。
                if (used.descriptor_storage.valid() &&
                    region.range.contains(used.descriptor_storage))
                    // 取所有已占用空间中最靠右的结束边界，
                    // 避免不同 Arena 的描述符存储空间发生重叠。
                    first = std::max(first, *used.descriptor_storage.limit());
            }
            if (required_pages <= end.raw() - first.raw()) {
                arena.descriptor_storage = Pages{first, required_pages};
                break;
            }
        }
        if (!arena.descriptor_storage.valid()) {
            return std::unexpected(PmmInitError::NoMetadataStorage);
        }
    }

    /*预留好描述符的物理存储空间后，为每个物理页框构造对应的描述符
     * 1.遍历每个Arena中的所有页框
     * 2.根据memory_判断页框的初始状态
     * 3.检查该页框是否被描述符数组自身占用
     * 4.在已划定的存储空间中构造Desc对象
     */
    for (auto& arena : arenas_) {

        // 遍历当前 Arena 中的每一个物理页框
        for (size_t offset = 0; offset < arena.range.page_count(); ++offset) {
            const usize index{offset};
            const Page page = page_at(arena, index);

            // 每处理一页,设置页框的默认状态
            State state = State::Reserved;
            usize reservation{Nil}; // 用来记录当前页框属于哪一条 Boot 内存保留记录

            /*从 memory_ 中找到当前页框所属的 Region，从而确定该页框的初始状态*/
            for (const auto& region : memory_) {
                if (!region.range.contains(page)) {
                    continue;
                }

                /*
                 * 命中 Ram，把状态改为 Free。
                 * 命中 Kernel、Firmware，保持初始的 Reserved。
                 * 命中 Boot，也保持 Reserved，但额外查找它属于哪条 Boot 保留记录。
                 */
                if (region.kind == Region::Kind::Ram) {
                    state = State::Free;
                } else if (region.kind == Region::Kind::Boot) {
                    // 查找这页属于哪条 Boot 保留记录
                    // Boot 页框不仅需要被标记为 Reserved，
                    // 还需要记录它具体属于哪一条 Boot 保留记录，以便后续能够独立回收
                    for (size_t id = 0; id < reservations_.size(); ++id) {
                        if (reservations_[id].range.contains(page)) {
                            reservation = usize{id};
                            break;
                        }
                    }
                    libk_assert((reservation != Nil));
                }
                break;
            }

            /*
             * 当前页框虽然可能被标记为 Free，但也可能已被某个 Arena
             * 用于存放描述符。遍历所有 Arena，检查当前页框是否被元数据占用。
             * 若已占用，则将其标记为 Reserved，防止描述符存储空间被再次分配。
             */
            for (const auto& used : arenas_) {
                if (used.descriptor_storage.contains(page)) {
                    state = State::Reserved;
                    reservation = Nil;
                    break;
                }
            }

            // 创建描述符对象
            const Desc descriptor =
                state == State::Free ? Desc::free() : Desc::reserved(reservation);
            // 将描述符构造到指定的内存位置
            libk::construct_at(&descriptor_at(arena, index), descriptor);
        }
    }

    /*所有页的 Desc 都建立之后, 将空闲页框对应的描述符串联成空闲链表*/
    for (auto& arena : arenas_) {
        for (size_t offset = arena.range.page_count(); offset > 0; --offset) {
            const usize index{offset - 1};
            if (descriptor_at(arena, index).state() == State::Free) {
                push_free(arena, index);
            }
        }
    }
    libk_assert(verify_invariants_unlocked());
    return {};
}

// Includes external resources; allocator ownership remains a separate fact.
bool Pmm::covers(Pages range) const noexcept {
    if (!range.valid())
        return false;
    auto at = range.base();
    for (const auto& r : memory_) {
        if (*r.range.limit() <= at)
            continue;
        if (at < r.range.base())
            return false;
        if (*range.limit() <= *r.range.limit())
            return true;
        at = *r.range.limit();
    }
    return false;
}

Pmm::~Pmm() noexcept {
    libk_assert(outstanding_pages_ == 0);
    libk_assert(outstanding_group_pages_ == 0);
    libk_assert(outstanding_groups_ == 0);
    libk_assert(issued_reservations_ == 0);
}

bool Pmm::is_ram(Pages r) const noexcept {
    // Arenas are the immutable, coalesced RAM projection of memory_.
    return r.valid() &&
           std::ranges::any_of(arenas_, [&](const Arena& a) { return a.range.contains(r); });
}

/* 把一个物理地址，转换成它在内核直接映射区中的虚拟地址 - 带范围验证*/
auto Pmm::virt(pa_t address, usize size) const noexcept -> std::optional<va_t> {
    /*找出覆盖这段字节范围的物理页框范围 -> Pages */
    auto r = Pages::covering_bytes(address, size);
    if (!r)
        return std::nullopt;
    if (!is_ram(*r))
        return std::nullopt;
    
    /*计算从物理窗口起点到目标地址的距离。如果目标地址在起点之前，就没有有效的向前偏移。*/
    auto offset = direct_map_.pa.checked_distance_to(address);
    if (!offset || *offset > direct_map_.size || size > direct_map_.size - *offset)
        return std::nullopt;
    return direct_map_.va.checked_add(*offset);
}

/* 把一个虚拟地址，转换成它在内核直接映射区中的物理地址 - 带范围验证 */
auto Pmm::phys(va_t address, usize size) const noexcept -> std::optional<pa_t> {
    auto offset = direct_map_.va.checked_distance_to(address);
    if (!offset || *offset > direct_map_.size || size > direct_map_.size - *offset)
        return std::nullopt;
    auto pa = direct_map_.pa.checked_add(*offset);
    if (!pa)
        return std::nullopt;
    auto r = Pages::covering_bytes(*pa, size);
    if (!r || !is_ram(*r))
        return std::nullopt;
    return *pa;
}

auto Pmm::descriptor_at(Arena& arena, usize index) noexcept -> Desc& {
    libk_assert((index != Nil) && index < arena.range.page_count());
    const auto bytes = libk::checked_multiply(index, sizeof(Desc));
    libk_assert(bytes.has_value());
    const Page storage_page = arena.descriptor_storage.base();
    const pa_t storage_address = storage_page.base();
    const auto address = storage_address.checked_add(bytes.value());
    libk_assert(address.has_value());
    auto descriptor = ptr<Desc>(address.value());
    libk_assert(descriptor);
    return *descriptor.value();
}

/*按 Arena 内的页下标，找到对应的描述符，返回该描述符的引用*/
auto Pmm::descriptor_at(const Arena& arena, usize index) const noexcept -> const Desc& {
    libk_assert((index != Nil) && index < arena.range.page_count());
    const auto bytes = libk::checked_multiply(index, sizeof(Desc));
    libk_assert(bytes.has_value());
    const Page storage_page = arena.descriptor_storage.base();
    const pa_t storage_address = storage_page.base();
    const auto address = storage_address.checked_add(bytes.value());
    libk_assert(address.has_value());
    auto descriptor = ptr<const Desc>(address.value());
    libk_assert(descriptor);
    return *descriptor.value();
}

auto Pmm::bytes(Page page) noexcept -> byte* {
    auto mapped = ptr<byte>(page.base(), page_size);
    libk_assert(mapped);
    return mapped.value();
}

auto Pmm::bytes(Page page) const noexcept -> const byte* {
    auto mapped = ptr<const byte>(page.base(), page_size);
    libk_assert(mapped);
    return mapped.value();
}

/*将 Arena 起始页号与下标相加，得到物理页框编号*/
auto Pmm::page_at(const Arena& arena, usize index) noexcept -> Page {
    libk_assert((index != Nil) && index < arena.range.page_count());

    const auto frame = arena.range.base().checked_add(index);
    libk_assert(frame);
    return Page{*frame};
}

auto Pmm::index_of(const Arena& arena, Page page) noexcept -> usize {
    libk_assert(arena.range.contains(page));
    return usize{page.raw() - arena.range.base().raw()};
}

auto Pmm::public_state_of(State state) noexcept -> PageState {
    switch (state) {
    case State::Reserved:
        return PageState::Reserved;
    case State::Free:
        return PageState::Free;
    case State::Single:
    case State::Group:
        return PageState::Allocated;
    }
    libk_assert(false);
    return PageState::Reserved;
}

auto Pmm::global_frame_id_of(Page page) noexcept -> usize {
    libk_assert(page.valid());
    return usize{static_cast<size_t>(page.raw())};
}

auto Pmm::page_from(usize id) noexcept -> Page {
    libk_assert((id != Nil));
    const Page page{
        Page{static_cast<uintptr_t>(id)},
    };
    libk_assert(page.valid());
    return page;
}

auto Pmm::next_group_id() noexcept -> usize {
    /* 受到Desc.tag_的编码规则( (next_group_id + 1) << 2 | page_state )约束，
     * next_group_id = Nil，next_group_id + 1 = 0,
       next_group_id = 0,   next_group_id + 1 = 1,
       ...,
       因此 next_group_id  < (Nil >> 2) （即next_group_id + 1不能溢出，
       以8bit为例  tag = 111111 00, next_group_id+1对应最大为
     00111111，即next_group_id最大只能为00111110）
    */
    libk_assert(next_group_id_ < (Nil >> 2));
    return usize{next_group_id_++};
}

auto Pmm::find_arena(Page page) noexcept -> Arena* {
    for (auto& arena : arenas_) {
        if (arena.range.contains(page)) {
            return &arena;
        }
    }
    return nullptr;
}

auto Pmm::find_arena(Page page) const noexcept -> const Arena* {
    for (const auto& arena : arenas_) {
        if (arena.range.contains(page)) {
            return &arena;
        }
    }
    return nullptr;
}

auto Pmm::push_free(Arena& arena, usize index) noexcept -> void {
    Desc& descriptor = descriptor_at(arena, index);
    libk_assert(descriptor.state() == State::Free);
    descriptor.next = arena.free_head;
    arena.free_head = index;
    ++arena.free_count;
    ++free_;
    pressure();
}

auto Pmm::pop_free(Arena& arena) noexcept -> usize {
    if ((arena.free_head == Nil)) {
        return Nil;
    }
    const usize index = arena.free_head;
    Desc& descriptor = descriptor_at(arena, index);
    libk_assert(descriptor.state() == State::Free);
    arena.free_head = descriptor.next;
    descriptor.next = Nil;
    --arena.free_count;
    --free_;
    pressure();
    return index;
}

void Pmm::watch(Notify observer) noexcept {
    sync::Lock guard{lock_};
    observer_ = observer;
}
auto Pmm::configure(usize low, usize high, usize floor) noexcept -> bool {
    const auto total = page_count();
    sync::Lock guard{lock_};
    if (floor >= low || low >= high || high >= total)
        return false;
    low_ = low;
    high_ = high;
    floor_ = floor;
    pressure();
    if (observer_)
        observer_();
    return true;
}
auto Pmm::pressured() const noexcept -> bool {
    sync::Lock guard{lock_};
    return pressure_;
}
auto Pmm::reserve_pages() const noexcept -> usize {
    sync::Lock guard{lock_};
    return floor_;
}

// 根据当前空闲页数更新“内存是否紧张”的状态，并且只在状态发生变化时通知观察者
// 原来内存压力紧张,当调用此函数时，如果恢复到水位high_，则解除内存压力报警
// 原来内存压力不紧张，当调用此函数时，如果下降到水位low_，则报警内存压力
// 假如预警水位low_ == 0, 不会预警内存压力

void Pmm::pressure() noexcept {
    const auto active = pressure_ ? free_ < high_ : low_ && free_ <= low_;
    if (active != pressure_) {
        pressure_ = active;
        // 保存新状态后，再通知observer_处理
        if (observer_)
            observer_();
    }
}
auto Pmm::allocate_page() noexcept -> AllocateResult {
    return allocate_page(false);
}
auto Pmm::allocate_reserved() noexcept -> AllocateResult {
    return allocate_page(true);
}

/* 页面分配接口
 * reserve = false, 需要遵守 floor_ 水位, 空闲页降到 floor_ 时，拒绝分配
 * reserve = true, 跳过 floor_ 水位检查, 如果空闲链还有页面，可以继续尝试分配
 */
auto Pmm::allocate_page(bool reserve) noexcept -> AllocateResult {
    /*多个 CPU 可能同时请求页面，因此空闲链和计数器的更新需要互斥*/
    sync::Lock guard{lock_};

    /*保留水位检查*/
    if (!reserve && free_ <= floor_)
        return std::unexpected(AllocError::NoMemory);

    /* 遍历寻找有空闲页的arena*/
    for (auto& arena : arenas_) {
        // 摘下链头，取出空闲页
        const usize index = pop_free(arena);
        if ((index == Nil)) {
            continue;
        }

        Desc& descriptor = descriptor_at(arena, index);
        // 世代计数保护
        uint32_t generation = descriptor.gen + 1;
        if (generation == 0) {
            ++generation;
        }
        // 将这页的描述符改成单页持有状态
        descriptor = Desc::individual(generation);
        // 已分配页面 + 1
        ++outstanding_pages_;
        // 构造OwnedPage所有权对象并返回
        return (OwnedPage{
            *this,
            page_at(arena, index),
            generation,
        });
    }
    return std::unexpected(AllocError::NoMemory);
}

auto Pmm::group() noexcept -> PageGroup {
    sync::Lock guard{lock_};
    ++outstanding_groups_;
    return PageGroup{*this, next_group_id()};
}

auto Pmm::descriptor(usize id) noexcept -> Desc& {
    const auto page = page_from(id);
    auto* arena = find_arena(page);
    libk_assert(arena);
    return descriptor_at(*arena, index_of(*arena, page));
}

auto Pmm::allocate_page_into(PageGroup& group) noexcept -> GroupAllocateResult {
    sync::Lock guard{lock_};

    // 水位检查
    if (free_ <= floor_)
        return std::unexpected(AllocError::NoMemory);
    libk_assert(group.owner_.get() == this);
    libk_assert((group.id_ != Nil));

    for (auto& arena : arenas_) {
        // 遍历所有的arena，找到有空闲页的arena，
        // 取出空闲页相对于该arena的下标
        const usize index = pop_free(arena);
        if ((index == Nil)) {
            continue;
        }

        // 根据下标取出页描述符
        Desc& descriptor = descriptor_at(arena, index);
        // 页组持有期间暂时不用世代验证归属，但继续保存它；将来重新建立独立所有权时，再推进这个计数
        const uint32_t generation = descriptor.gen;
        // 取出对应的页框
        const Page page = page_at(arena, index);

        // 修改描述符状态，使其为页组分配态，并连接链表
        descriptor = Desc::group(group.id_, group.head_, generation);
        if (group.head_ != Nil) {
            this->descriptor(group.head_).prev = global_frame_id_of(page);
        }
        group.head_ = global_frame_id_of(page);

        // 更新共享状态
        ++group.page_count_;
        ++outstanding_pages_;
        ++outstanding_group_pages_;
        return (page);
    }

    return std::unexpected(AllocError::NoMemory);
}

/*
 * 批量给页组分配n页，true分配成功，false分配失败，并保持页组不变
 */
auto Pmm::grow(PageGroup& group, usize n) noexcept -> bool {
    libk_assert(group.owner_.get() == this);
    /* 大批量分配: n>8, 将n分解成多个8页批次，并循环调用grow小批量逻辑进行分配*/
    /* 之所以将批量分配分为大批量，和小批量是为了
     * 1. 分配过程中给其他 CPU 留出使用 PMM 的机会。
     * 2.  中途失败时，让目标组保持原样
     */
    if (n > 8) {
        if (n > free_page_count())
            return false;
        // 创建一个独立的临时组，如果失败，需要清理的页面全部集中在 pending 中
        auto pending = this->group();
        while (n) {
            const auto count = std::min(n, usize{8});
            // 中途分配失败的话，RAII会自动进行资源释放
            if (!grow(pending, count))
                return false;
            n -= count;
        }
        // 完成分配后将临时组的页面转交给目标组
        append(group, pending);
        return true;
    }

    /*小批量分配 n<=8 , 一次加锁，批量完成*/
    sync::Lock guard{lock_};
    // 统计所有arena的空闲页，新增页面可以来自不同的Arena
    usize available{};
    for (const auto& arena : arenas_)
        available += arena.free_count;

    // 如果请求大于水位，申请失败
    // 使用std::min 是为了避免 两数相减产生下溢，使得最小结果为0
    if (n > available - std::min(available, floor_))
        return false;

    /* n <= 8 遍历每个arena,逐个arena分配所需的页面*/
    for (auto& arena : arenas_) {
        // 当前arena可为这次分配的匀出的页数
        const auto count = std::min(n, arena.free_count);
        for (usize i = 0; i < count; ++i) {
            const auto index = pop_free(arena);
            auto& desc = descriptor_at(arena, index);
            const auto page = page_at(arena, index);
            desc = Desc::group(group.id_, group.head_, desc.gen);
            if (group.head_ != Nil)
                descriptor(group.head_).prev = global_frame_id_of(page);
            group.head_ = global_frame_id_of(page);
        }
        group.page_count_ += count;
        outstanding_pages_ += count;
        outstanding_group_pages_ += count;
        n -= count;
        if (!n)
            break;
    }
    return true;
}

/*将源组持有的全部页面转交给目标组，并注销源组, 调用者需要保证独占使用这两个页组。
 * 连接方式： dst = head -> src -> dst, 将src管理的链表接到dst前面去
 */
void Pmm::append(PageGroup& dst, PageGroup& src) noexcept {
    libk_assert(dst.owner_.get() == this && src.owner_.get() == this && &dst != &src);

    /* 调用者保证独占使用这两个页组。
     * 因此，可以先在不持有 PMM 全局锁的情况下，逐页修改源组页面的归属标签，
     * 避免处理大量页面时一直阻挡其他无关页面的分配和回收。
     */
    usize tail = Nil;
    // 更新状态描述符，重新指定页组所有者，遍历完成后，获取链表尾节点
    for (usize index = src.head_; index != Nil;) {
        auto& d = descriptor(index);
        libk_assert(d.owns(src.id_));
        d.relabel(dst.id_);
        tail = index;
        index = d.next;
    }
    sync::Lock guard{lock_};
    // 将src管理的链表接到dst管理的链表上去，只有src链表具有管理的页的时候才需要接
    if (tail != Nil) {
        descriptor(tail).next = dst.head_;
        if (dst.head_ != Nil)
            descriptor(dst.head_).prev = tail;
        dst.head_ = src.head_;
    }
    // 更新状态变量
    dst.page_count_ += src.page_count_;
    libk_assert(outstanding_groups_ != 0);
    --outstanding_groups_;
    // 释放src页组的所有权
    src.disarm();
}

/*
 * 将一个页框从page_group中取出并转交给OwnedPage单独管理,成功返回一个OwnedPage
 */
auto Pmm::detach_page(PageGroup& group, Page page) noexcept -> std::optional<OwnedPage> {
    sync::Lock guard{lock_};
    libk_assert(group.owner_.get() == this);
    libk_assert((group.id_ != Nil));

    // 找到page所在的arena
    auto* arena = find_arena(page);
    if (!arena)
        return std::nullopt;

    // 找到page对应的描述符
    auto& d = descriptor_at(*arena, index_of(*arena, page));
    // 确保描述符是被组管理的
    if (!d.owns(group.id_))
        return std::nullopt;

    /* 从双向链表中摘掉页面
     head_
      │
      ▼
     [页 201] ⇄ [页 101] ⇄ [页 102]
    */
    // 先修改前一个节点的 next
    if (d.prev == Nil) {
        // 此情况是若摘除的页面是链表的头节点
        group.head_ = d.next;
    } else {
        // 此情况是若摘除页面是链表的中间节点
        descriptor(d.prev).next = d.next;
    }
    // 再修改后一个节点的 prev
    if (d.next != Nil) {
        descriptor(d.next).prev = d.prev;
    }

    /*更新描述符状态*/
    // 页要转换成独立所有权，于是更新世代计数
    auto generation = d.gen + 1;
    if (!generation) {
        ++generation;
    }
    d = Desc::individual(generation);

    // 更新共享状态
    --group.page_count_;
    --outstanding_group_pages_;
    return OwnedPage{*this, page, generation};
}

auto Pmm::detach_group_head(PageGroup& group) noexcept -> std::optional<OwnedPage> {
    sync::Lock guard{lock_};
    libk_assert(group.owner_.get() == this);
    libk_assert((group.id_ != Nil));
    if ((group.head_ == Nil)) {
        libk_assert(group.page_count_ == 0);
        return std::nullopt;
    }

    const Page page = page_from(group.head_);
    Arena* const arena = find_arena(page);
    libk_assert(arena != nullptr);
    Desc& descriptor = descriptor_at(*arena, index_of(*arena, page));
    // 确保此次操作是属于页组操作
    libk_assert(descriptor.state() == State::Group);
    libk_assert(descriptor.owner() == group.id_);

    const usize next = descriptor.next;
    // 独立所有权页更新，世代计数+
    uint32_t generation = descriptor.gen + 1;
    if (generation == 0) {
        ++generation;
    }
    // 更新页描述符
    descriptor = Desc::individual(generation);
    // 更新页组链表
    group.head_ = next;
    if (next != Nil)
        this->descriptor(next).prev = Nil;

    libk_assert(group.page_count_ != 0);
    --group.page_count_;

    libk_assert(outstanding_group_pages_ != 0);
    --outstanding_group_pages_;
    return std::optional<OwnedPage>{OwnedPage{*this, page, generation}};
}

/*将一个单页所有权对象OwnedPage管理的页框转交给页组,成功返回true*/
auto Pmm::attach_page(PageGroup& group, OwnedPage& page) noexcept -> bool {
    sync::Lock guard{lock_};
    libk_assert(group.owner_.get() == this);
    libk_assert((group.id_ != Nil));

    /*输入合法性检查: 空的ownedpage会拒绝; pmm A 管理的 ownedpage 不能给 pmm B 操作*/
    if (page.h_.get().owner != this || !page.h_.get().page.valid()) {
        return false;
    }

    Arena* const arena = find_arena(page.h_.get().page);
    if (arena == nullptr) {
        return false;
    }
    Desc& descriptor = descriptor_at(*arena, index_of(*arena, page.h_.get().page));
    if (descriptor.state() != State::Single || descriptor.gen != page.h_.get().gen) {
        return false;
    }
    // 更新描述符状态，改为页组分配态，由于独立所有权没有新生，世代计数不用更新，于是暂存
    descriptor = Desc::group(group.id_, group.head_, page.h_.get().gen);
    // 接入页组管理的双向链表，头插
    if (group.head_ != Nil)
        this->descriptor(group.head_).prev = global_frame_id_of(page.h_.get().page);
    group.head_ = global_frame_id_of(page.h_.get().page);

    // 更新共享状态
    ++group.page_count_;
    ++outstanding_group_pages_;
    // 将page的所有权释放，但不会调用ownedpage真正的资源释放逻辑，于是ownedpage析构时不会自动释放页框
    page.disarm();
    return true;
}

auto Pmm::group_contains(const PageGroup& group, Page page) const noexcept -> bool {
    libk_assert(group.owner_.get() == this);
    const auto* arena = find_arena(page);
    if (!arena)
        return false;
    const auto& desc = descriptor_at(*arena, index_of(*arena, page));
    // The descriptor is the ownership authority; the chain is only the group's release index.
    return desc.owns(group.id_);
}

/*单页释放
 * page: 需要释放的页框
 * generation：世代计数，页分配时会分配一个世代计数，释放时带着世代计数释放
 */
auto Pmm::release(Page page, uint32_t generation) noexcept -> void {
    // 释放过程中，描述符，空闲链，计数器都要更新，需要锁保护
    sync::Lock guard{lock_};

    // 通过页框号找到管理它的Arena
    Arena* arena = find_arena(page);
    libk_assert(arena != nullptr);

    // 计算该页框相对于Arena的起点下标
    const usize index = index_of(*arena, page);
    // 根据下标找到管理页框的描述符
    Desc& descriptor = descriptor_at(*arena, index);
    // 确保释放的页是通过单页持有分配获取的
    libk_assert(descriptor.state() == State::Single);
    // 世代计数保护 分配时的世代计数 需要 等于释放时的世代计数
    libk_assert(descriptor.gen == generation);
    // 将该页改为空闲状态
    descriptor = Desc::free(generation);
    // 页面计数器 - 1
    --outstanding_pages_;
    // 将页放回空闲链
    push_free(*arena, index);
}

auto Pmm::release_group_head(PageGroup& group) noexcept -> void {
    sync::Lock guard{lock_};
    // 当前的pmm要操作这个页组，页组必须属于当前pmm且需要有效
    libk_assert(group.owner_.get() == this);
    libk_assert((group.id_ != Nil));

    // 要释放页组头部页，头部必须存在，计数器也必须支持减1
    libk_assert((group.head_ != Nil));          // 后续根据组头寻找页面
    libk_assert(group.page_count_ != 0);        // 后续本组页减1
    libk_assert(outstanding_pages_ != 0);       // 后续全局已分配页减1
    libk_assert(outstanding_group_pages_ != 0); // 后续全局组页减1

    // 找到头部页面的Arena
    const Page page = page_from(group.head_);
    Arena* arena = find_arena(page);
    libk_assert(arena != nullptr);
    // 找到头部页面的描述符
    const usize index = index_of(*arena, page);
    Desc& descriptor = descriptor_at(*arena, index);

    // 当前要把这一页当作“这个页组成员”释放，因此描述符必须证明这一点
    libk_assert(descriptor.state() == State::Group);
    libk_assert(descriptor.owner() == group.id_);

    const usize next = descriptor.next;
    const uint32_t generation = descriptor.gen;

    // 描述符状态更改为空闲态
    descriptor = Desc::free(generation);
    // 将页面归还到空闲页链表管理
    push_free(*arena, index);

    // 将页面从页组链表中摘除，并将next设置为头节点
    group.head_ = next;
    if (next != Nil)
        this->descriptor(next).prev = Nil;

    // 更新共享状态
    --group.page_count_;
    --outstanding_pages_;
    --outstanding_group_pages_;
}

auto Pmm::release(PageGroup& group) noexcept -> void {
    libk_assert(group.owner_.get() == this);
    libk_assert((group.id_ != Nil));

    // 无锁访问page_count_ 依赖约定: 调用者独占操作这个页组，其他线程不会同时修改它。
    while (group.page_count_ != 0) {
        release_group_head(group);
    }

    sync::Lock guard{lock_};
    libk_assert((group.head_ == Nil));
    libk_assert(outstanding_groups_ != 0);

    --outstanding_groups_;

    // 释放group的所有权
    group.disarm();
}

/* 领取保留记录中的一条可领取凭证*/
auto Pmm::take_boot() noexcept -> std::optional<BootPages> {
    sync::Lock guard{lock_};
    // 遍历保留记录，并寻找第一条尚未领取的记录
    for (size_t id = 0; id < reservations_.size(); ++id) {
        auto& record = reservations_[id];
        if (record.state != ReservationState::Available) {
            continue;
        }

        // 找到后更改保留记录状态，并直接返回凭据，页面资源本身依然受保护
        record.state = ReservationState::Issued;
        ++issued_reservations_;
        BootPages reservation{*this, id};
        return std::optional<BootPages>{std::move(reservation)};
    }
    return std::nullopt;
}

auto Pmm::take_boot(Pages range) noexcept -> std::optional<BootPages> {
    sync::Lock guard{lock_};
    if (!range.valid()) {
        return std::nullopt;
    }
    for (size_t id = 0; id < reservations_.size(); ++id) {
        auto& record = reservations_[id];
        if (record.state != ReservationState::Available || record.range.base() != range.base() ||
            record.range.page_count() != range.page_count()) {
            continue;
        }
        record.state = ReservationState::Issued;
        ++issued_reservations_;
        BootPages reservation{*this, id};
        return std::optional<BootPages>{std::move(reservation)};
    }
    return std::nullopt;
}

/* 将一段启动保留区域的页面归还 PMM，让它们可以参与普通分配。*/
auto Pmm::reclaim(BootPages&& reservation) noexcept -> size_t {
    sync::Lock guard{lock_};
    libk_assert(reservation.h_.get().owner == this);
    libk_assert(reservation.h_.get().id < reservations_.size());
    libk_assert(reservations_[reservation.h_.get().id].state == ReservationState::Issued);

    usize id{reservation.h_.get().id};
    // 遍历保留记录中的页框，并将保留页归还到空闲页管理
    for (const Page page : reservations_[id].range) {
        Arena* arena = find_arena(page);
        libk_assert(arena != nullptr);

        const usize index = index_of(*arena, page);
        Desc& desc = descriptor_at(*arena, index);

        libk_assert(desc.state() == State::Reserved);
        libk_assert(desc.owner() == id);

        desc = Desc::free(desc.gen);
        push_free(*arena, index);
    }
    
    // 更新保留记录状态
    reservations_[id].state = ReservationState::Consumed;
    --issued_reservations_;
    // 返回 要求归还的保留记录页
    const size_t reclaimed = reservations_[id].range.page_count();
    (void) reservation.h_.release();
    libk_assert(verify_invariants_unlocked());
    return (reclaimed);
}

/*将这条保留记录的页框交给一个新的 PageGroup 管理*/
auto Pmm::adopt(BootPages&& reservation) noexcept -> PageGroup {
    sync::Lock guard{lock_};
    libk_assert(reservation.h_.get().owner == this);
    libk_assert(reservation.h_.get().id < reservations_.size());
    libk_assert(reservations_[reservation.h_.get().id].state == ReservationState::Issued);

    const usize reservation_id{reservation.h_.get().id};
    //新建一个页组
    const usize group_id = next_group_id();
    PageGroup pages{*this, group_id};
    ++outstanding_groups_;
    
    for (const Page page : reservations_[reservation_id].range) {
        Arena* const arena = find_arena(page);
        libk_assert(arena != nullptr);
        Desc& descriptor = descriptor_at(*arena, index_of(*arena, page));
        libk_assert(descriptor.state() == State::Reserved);
        libk_assert(descriptor.owner() == reservation_id);

        // 更新页组链表
        // 只有将来重新建立独立所有权时，再推进这个世代计数
        const uint32_t generation = descriptor.gen;
        descriptor = Desc::group(group_id, pages.head_, generation);
        if (pages.head_ != Nil)
            this->descriptor(pages.head_).prev = global_frame_id_of(page);
        pages.head_ = global_frame_id_of(page);
        // 更新共享状态
        ++pages.page_count_;
        ++outstanding_pages_;
        ++outstanding_group_pages_;
    }

    // 更新保留记录状态
    reservations_[reservation_id].state = ReservationState::Consumed;
    --issued_reservations_;

    // 释放保留记录凭据的所有权(凭据置空)
    (void) reservation.h_.release();
    libk_assert(verify_invariants_unlocked());
    return pages;
}

auto Pmm::boot_range(usize id) const noexcept -> Pages {
    sync::Lock guard{lock_};
    libk_assert(id < reservations_.size() && reservations_[id].state == ReservationState::Issued);
    return reservations_[id].range;
}

// Bootpages 析构逻辑，归还处理凭据，但页面依然出于保护当中
void Pmm::cancel(usize id) noexcept {
    sync::Lock guard{lock_};
    libk_assert(id < reservations_.size());
    auto& r = reservations_[id];
    libk_assert(r.state == ReservationState::Issued);
    r.state = ReservationState::Available;
    --issued_reservations_;
}

auto Pmm::contains(Page page) const noexcept -> bool {
    sync::Lock guard{lock_};
    return find_arena(page) != nullptr;
}

auto Pmm::state_of(Page page) const noexcept -> QueryResult {
    sync::Lock guard{lock_};
    const Arena* arena = find_arena(page);
    if (arena == nullptr) {
        return std::unexpected(QueryError::NotManaged);
    }
    return (public_state_of(descriptor_at(*arena, index_of(*arena, page)).state()));
}

auto Pmm::page_count() const noexcept -> size_t {
    sync::Lock guard{lock_};
    size_t count = 0;
    for (const auto& arena : arenas_) {
        count += arena.range.page_count();
    }
    return count;
}

auto Pmm::free_page_count() const noexcept -> size_t {
    sync::Lock guard{lock_};
    return free_;
}

auto Pmm::arena_count() const noexcept -> size_t {
    sync::Lock guard{lock_};
    return arenas_.size();
}

auto Pmm::metadata_page_count() const noexcept -> size_t {
    sync::Lock guard{lock_};
    size_t count = 0;
    for (const auto& arena : arenas_) {
        count += arena.descriptor_storage.page_count();
    }
    return count;
}

auto Pmm::stats() const noexcept -> PmmStats {
    sync::Lock guard{lock_};
    PmmStats result{
        .arena_count = arenas_.size(),
        .boot_reservations = reservations_.size(),
    };
    for (const auto& arena : arenas_) {
        result.metadata_pages += arena.descriptor_storage.page_count();
        for (size_t offset = 0; offset < arena.range.page_count(); ++offset) {
            switch (descriptor_at(arena, usize{offset}).state()) {
            case State::Reserved:
                ++result.reserved_pages;
                break;
            case State::Free:
                ++result.free_pages;
                break;
            case State::Single:
            case State::Group:
                ++result.allocated_pages;
                break;
            }
        }
    }
    size_t indexed_free{};
    for (const auto& arena : arenas_) {
        indexed_free += arena.free_count;
    }
    libk_assert(result.free_pages == indexed_free);
    libk_assert(result.allocated_pages == outstanding_pages_);
    return result;
}

auto Pmm::verify(const Arena& arena) const noexcept -> bool {
    size_t indexed = 0;
    usize current = arena.free_head;
    while ((current != Nil)) {
        if (current >= arena.range.page_count() || indexed >= arena.range.page_count()) {
            return false;
        }
        const Desc& descriptor = descriptor_at(arena, current);
        if (descriptor.state() != State::Free) {
            return false;
        }
        current = descriptor.next;
        ++indexed;
    }

    size_t free = 0;
    for (size_t offset = 0; offset < arena.range.page_count(); ++offset) {
        const Desc& descriptor = descriptor_at(arena, usize{offset});
        if (descriptor.state() == State::Free) {
            ++free;
        }
    }
    return indexed == free && indexed == arena.free_count;
}

auto Pmm::verify_invariants() const noexcept -> bool {
    sync::Lock guard{lock_};
    return verify_invariants_unlocked();
}

auto Pmm::verify_invariants_unlocked() const noexcept -> bool {
    size_t allocated = 0;
    size_t grouped = 0;
    size_t issued = 0;

    for (size_t index = 0; index < arenas_.size(); ++index) {
        const Arena& arena = arenas_[index];
        if (!arena.range.valid() || !arena.descriptor_storage.valid() || !verify(arena)) {
            return false;
        }

        bool storage_is_managed = false;
        for (const auto& owner : arenas_) {
            storage_is_managed =
                storage_is_managed || owner.range.contains(arena.descriptor_storage);
        }
        if (!storage_is_managed) {
            return false;
        }
        for (const Page page : arena.descriptor_storage) {
            const Arena* owner = find_arena(page);
            if (owner == nullptr ||
                descriptor_at(*owner, index_of(*owner, page)).state() != State::Reserved) {
                return false;
            }
        }

        for (size_t offset = 0; offset < arena.range.page_count(); ++offset) {
            const Desc& descriptor = descriptor_at(arena, usize{offset});

            if (descriptor.state() == State::Single) {
                if (descriptor.gen == 0) {
                    return false;
                }
                ++allocated;
            } else if (descriptor.state() == State::Group) {
                if ((descriptor.owner() == Nil)) {
                    return false;
                }
                if ((descriptor.next != Nil)) {
                    const Page next_page = page_from(descriptor.next);
                    const Arena* next_arena = find_arena(next_page);
                    if (next_arena == nullptr) {
                        return false;
                    }
                    const Desc& next = descriptor_at(*next_arena, index_of(*next_arena, next_page));
                    if (next.state() != State::Group || next.owner() != descriptor.owner()) {
                        return false;
                    }
                }
                ++allocated;
                ++grouped;
            } else if (descriptor.state() == State::Reserved && (descriptor.owner() != Nil)) {
                const usize reservation = descriptor.owner();
                if (reservation >= reservations_.size() ||
                    reservations_[reservation].state == ReservationState::Consumed) {
                    return false;
                }
            }
        }

        for (size_t other = index + 1; other < arenas_.size(); ++other) {
            if (arena.range.intersects(arenas_[other].range) ||
                arena.descriptor_storage.intersects(arenas_[other].descriptor_storage)) {
                return false;
            }
        }
    }

    for (size_t id = 0; id < reservations_.size(); ++id) {
        const ReservationRecord& reservation = reservations_[id];
        if (!reservation.range.valid()) {
            return false;
        }
        if (reservation.state == ReservationState::Issued) {
            ++issued;
        }
        if (reservation.state == ReservationState::Consumed) {
            continue;
        }
        for (const Page page : reservation.range) {
            const Arena* arena = find_arena(page);
            if (arena == nullptr) {
                return false;
            }
            const Desc& descriptor = descriptor_at(*arena, index_of(*arena, page));
            if (descriptor.state() != State::Reserved || descriptor.owner() != usize{id}) {
                return false;
            }
        }
    }

    return allocated == outstanding_pages_ && grouped == outstanding_group_pages_ &&
           issued == issued_reservations_;
}

} // namespace mm
