#include <cpu/cpu.hpp>
#include <irq/irq.hpp>
#include <cpu/ipi.hpp>
#include <object/pool.hpp>
#include <boot/info.hpp>
#include <trap.hpp>
#include <console.hpp>
#if TEST_ENABLED
#include <test/boot.hpp>
#endif
#include <panic.hpp>
#include <trace.hpp>
#include <memory>
#include <libk/scope_guard.hpp>

[[noreturn]] static void secondary(void*, usize) noexcept;

[[noreturn]] static void idle_entry(void* arg) noexcept {
    auto& cpu = *static_cast<Cpu*>(arg);
    const auto n = cpu.enter();
    // Each hart reports completion after its own release. No startup spin or
    // snapshot state is needed; the last entrant observes all online CPUs.
    if (n == cpu.cpus->count()) console::print<"cpu: online={}\n">(n);
    if (cpu.id == Cpus::boot_id()) {
#if TEST_ENABLED
        test::runtime(cpu);
#endif
        console::print<"runtime: entered\n">();
    }
    for (;;) {
        sync::Irq interrupts;
        cpu.dispatcher().resched();
        // WFI wakes for a locally enabled interrupt even with global IRQs masked.
        // Keep the ready check and sleep indivisible; restore delivers the trap.
        arch::wait_for_interrupt();
    }
}


void Cpu::wake_work() noexcept {
    libk_assert(worker_thread && sched::wake(*cpus, worker_thread.get()));
}

Cpu::~Cpu() noexcept {
    dispatcher_storage.reset();
    if (idle_thread) {
        libk_assert(idle_thread.destroy());
        idle_thread.reset();
    }
    if (log) std::destroy_at(log);
    if (panic) std::destroy_at(panic);
}

auto Cpu::prepare(mm::KSpace& vm, time::Clock& clock, mm::Stack* boot_stack) noexcept -> bool {
    auto& pmm = objects.pmm();
    if (!boot_stack) {
        auto stack = mm::Stack::create(vm);
        if (!stack) return false;
        init_stack.emplace(std::move(*stack));
    }
    auto emergency = mm::Stack::create(vm);
    if (!emergency) return false;
    emergency_stack.emplace(std::move(*emergency));

    static_assert(sizeof(PanicSlot) <= mm::page_size && sizeof(trace::Ring) <= mm::page_size);
    auto page = pmm.allocate_page();
    if (!page) return false;
    panic_page = std::move(*page);
    panic = std::construct_at(reinterpret_cast<PanicSlot*>(panic_page.bytes()));
    panic->cpu = id;
    panic->hardware = hw;
    panic->registry = cpus;
    if (trace::enabled()) {
        auto history = pmm.allocate_page();
        if (!history) return false;
        trace_page = std::move(*history);
        log = std::construct_at(reinterpret_cast<trace::Ring*>(trace_page.bytes()));
    }
    auto stack = mm::Stack::create(vm);
    if (!stack) return false;
    auto idle = objects.get<Thread>().create(std::move(*stack), Env::kernel(vm),
        Thread::KernelStart{idle_entry, this}, Thread::Kind::Idle);
    if (!idle) return false;
    idle_thread = std::move(*idle).publish();
    entry = {.owner = this, .emergency_stack = emergency_stack->top()};
    dispatcher_storage.emplace(*this, this->idle(), clock);
    const auto top = boot_stack ? boot_stack->top() : init_stack->top();
    libk_assert(top && !(top & 15U));

    start = {.hart = hw.raw, 
            .root = vm.cpu_root(), 
            .stack = top,
            .arg = this, 
            .entry = secondary};
            
    // No fallible operation may follow transfer of the currently executing stack.
    if (boot_stack) init_stack.emplace(std::move(*boot_stack));
    return true;
}

auto Cpu::enter() noexcept -> usize {
    libk_assert(current == &idle() && idle().state() == Thread::State::Running);
    libk_assert(entry.stack == idle().stack_top() && !online());
    // Pair with request_stop: a late entrant must observe the stop, or the
    // requester must observe online and send an IPI.
    online_.store(true, std::memory_order_seq_cst);
    if (__atomic_load_n(&entry.stop, __ATOMIC_SEQ_CST))
        ::panic("CPU stopped during startup");
    return cpus->online_.fetch_add(1, std::memory_order_acq_rel) + 1;
}

void Cpu::request_stop() noexcept {
    __atomic_store_n(&entry.stop, usize{1}, __ATOMIC_SEQ_CST);
    if (online_.load(std::memory_order_seq_cst)) (void)send_ipi(hw);
}

Cpus::~Cpus() noexcept {
    for (auto* cpu : cpus_) std::destroy_at(cpu);
}

auto Cpus::add(CpuHwId hw, object::Objects& objects, cap::Graph& grants,
               mm::KSpace& vm, time::Clock& clock, mm::Stack* boot_stack) noexcept -> bool {
    if (cpus_.size() == MaxCpus) return false;
    auto page = pages_.owner().allocate_page();
    if (!page) return false;
    auto* cpu = std::construct_at(reinterpret_cast<Cpu*>(page->bytes()),
                                 CpuId{cpus_.size()}, hw, *this, objects, grants);
    libk::scope_exit rollback{[&]() noexcept { std::destroy_at(cpu); }};
    if (!cpu->prepare(vm, clock, boot_stack)) return false;
    libk_assert(pages_.attach(std::move(*page)));
    libk_assert(cpus_.try_push_back(cpu));
    (void)rollback.release();
    return true;
}

void Cpu::install(usize hart) noexcept {
    libk_assert(hw.raw == hart && !arch::interrupts_enabled());
    arch::install(entry);
    libk_assert(arch::local() == &entry && arch::install_trap());
    idle().env().kernel_vspace()->root().adopt(*this);
    arch::enable_ext_irq();
}

void Cpus::start() noexcept {
    for (usize i = 1; i < count(); ++i) {
        auto& cpu = *get(CpuId{i});
        // Publish after the entire CPU list and shared kernel state are ready.
        __atomic_store_n(&cpu.start.ready, CPU_START_READY, __ATOMIC_RELEASE);
        const auto pa = pages_.owner().phys(mm::va_t{reinterpret_cast<usize>(&cpu.start)}, sizeof(cpu.start));
        libk_assert(pa);
        const auto started = arch::start_secondary(cpu.hw.raw, boot_layout.secondary.pa, pa->raw());
        if (!started) {
            console::print<"cpu: start hart={} error={}\n">(cpu.hw.raw, started.error());
            panic("secondary CPU start failed");
        }
    }
    auto& clock = get(boot_id())->dispatcher().clock();
    const auto deadline = libk::checked_add(clock.rd_ticks(), *clock.ticks<5, time::s>());
    libk_assert(deadline);
    // Boot has not entered idle yet. Publish userspace only after every peer
    // can consume the mail and hardware receipts it will be required to ACK.
    while (online_.load(std::memory_order_acquire) + 1 != count()) {
        if (clock.rd_ticks() >= *deadline) {
            for (usize i = 1; i < count(); ++i) {
                const auto& cpu = *get(CpuId{i});
                if (!cpu.online()) console::print<"cpu: online timeout hart={}\n">(cpu.hw.raw);
            }
            panic("secondary CPU online timeout");
        }
    }
}

[[noreturn]] static void secondary(void* arg, usize hart) noexcept {
    auto* cpu = static_cast<Cpu*>(arg);
    libk_assert(cpu);
    cpu->install(hart);
    cpu->dispatcher().enter_idle();
}

auto current_cpu() noexcept -> Cpu& {
    auto* cpu = Cpu::local();
    libk_assert(cpu);
    return *cpu;
}

void Cpus::attach_irq(irq::Ctl& controller) noexcept {
    sync::Lock guard{irq_lock_};
    controller.next_ = interrupts_;
    interrupts_ = &controller;
}
void Cpus::detach_irq(irq::Ctl& controller) noexcept {
    sync::Lock guard{irq_lock_};
    for (auto** link = &interrupts_; *link; link = &(*link)->next_)
        if (*link == &controller) { *link = controller.next_; controller.next_ = nullptr; return; }
    libk_assert(false);
}
void Cpus::dispatch_irq(CpuId cpu) noexcept {
    sync::Lock guard{irq_lock_};
    for (auto* controller = interrupts_; controller; controller = controller->next_)
        if (controller->config_.cpu == cpu.raw) controller->dispatch();
}
