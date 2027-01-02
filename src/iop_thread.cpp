// =============================================================================
//  VESPERA PS2 EMULATOR -- IOP side minimal thread manager (HLE skeleton)
//  File: src/iop_thread.cpp
// =============================================================================
#include "vsr/iop_thread.h"
#include "vsr/logger.h"

#include <algorithm>
#include <cstring>

namespace vsr {

static constexpr u32 kInvalidHandle = 0xFFFFFFFFu;

IopThreadManager::IopThreadManager() { reset(); }

void IopThreadManager::reset() {
    for (u32 i = 0; i < MAX_THREADS; ++i) {
        threads_[i] = IopThread{};
    }
    ready_.clear();
    current_ = 0;
    next_tid_ = 1;
    entries_reached_ = 0;
    seq_ = 0;
}

// -----------------------------------------------------------------------------
// Slot helpers
// -----------------------------------------------------------------------------
IopThread* IopThreadManager::find_free_slot() {
    for (u32 i = 0; i < MAX_THREADS; ++i) {
        if (threads_[i].state == IopThreadState::Inactive) return &threads_[i];
    }
    return nullptr;
}

IopThread* IopThreadManager::slot_by_tid(u32 tid) {
    if (tid == 0) return nullptr;
    for (u32 i = 0; i < MAX_THREADS; ++i) {
        if (threads_[i].state != IopThreadState::Inactive && threads_[i].tid == tid)
            return &threads_[i];
    }
    return nullptr;
}

const IopThread* IopThreadManager::get(u32 tid) const {
    return const_cast<IopThreadManager*>(this)->slot_by_tid(tid);
}

const IopThread* IopThreadManager::current() const { return get(current_); }

const IopThread* IopThreadManager::find_by_name(const char* name) const {
    if (!name || !*name) return nullptr;
    for (u32 i = 0; i < MAX_THREADS; ++i) {
        const IopThread& t = threads_[i];
        if (t.state != IopThreadState::Inactive && t.name == name) return &t;
    }
    return nullptr;
}

void IopThreadManager::enqueue_ready(u32 tid) {
    for (u32 t : ready_) {
        if (t == tid) return;
    }
    ready_.push_back(tid);
}

void IopThreadManager::remove_ready(u32 tid) {
    ready_.erase(std::remove(ready_.begin(), ready_.end(), tid), ready_.end());
}

// -----------------------------------------------------------------------------
// Thread lifecycle skeletons
// -----------------------------------------------------------------------------
u32 IopThreadManager::create_thread(u32 entry_pc, u32 gp, u32 stack_size,
                                   const char* name, u32 priority) {
    IopThread* t = find_free_slot();
    if (!t) return kInvalidHandle;

    t->tid = next_tid_++;
    if (next_tid_ == 0) next_tid_ = 1;  // tid 0 is reserved
    t->name = name ? name : "";
    t->entry_pc = entry_pc;
    t->gp = gp;
    t->stack_size = stack_size;
    t->priority = priority;
    t->pc = entry_pc;
    t->state = IopThreadState::Dormant;
    t->gpr[28] = gp;        // GP
    t->gpr[25] = entry_pc;  // t9 = entry address
    t->delay_ticks = 0;
    t->exit_code = 0;
    t->reached_entry = false;
    t->spawn_seq = ++seq_;
    return t->tid;
}

u32 IopThreadManager::start_thread(u32 tid, u32 /*arg*/) {
    IopThread* t = slot_by_tid(tid);
    if (!t) return kInvalidHandle;
    if (t->state != IopThreadState::Dormant) return kInvalidHandle;
    t->state = IopThreadState::Ready;
    enqueue_ready(tid);
    return 0;
}

u32 IopThreadManager::exit_thread(u32 tid, u32 exit_code) {
    IopThread* t = slot_by_tid(tid);
    if (!t) return kInvalidHandle;
    if (t->state == IopThreadState::Zombie || t->state == IopThreadState::Inactive)
        return kInvalidHandle;
    remove_ready(tid);
    t->state = IopThreadState::Zombie;
    t->exit_code = exit_code;
    if (current_ == tid) current_ = 0;
    return 0;
}

u32 IopThreadManager::change_thread_priority(u32 tid, u32 priority) {
    IopThread* t = slot_by_tid(tid == 0 ? current_ : tid);
    if (!t) return kInvalidHandle;
    if (t->state == IopThreadState::Dormant) return kInvalidHandle;
    const u32 old = t->priority;
    t->priority = priority;
    return old;
}

u32 IopThreadManager::delay_thread(u32 ticks) {
    IopThread* t = slot_by_tid(current_);
    if (!t) return kInvalidHandle;
    remove_ready(t->tid);
    t->state = IopThreadState::Waiting;
    t->delay_ticks = ticks;
    current_ = 0;
    return 0;
}

u32 IopThreadManager::get_thread_id() const { return current_; }

void IopThreadManager::tick() {
    for (u32 i = 0; i < MAX_THREADS; ++i) {
        IopThread& t = threads_[i];
        if (t.state != IopThreadState::Waiting) continue;
        if (t.delay_ticks > 0) --t.delay_ticks;
        if (t.delay_ticks == 0) {
            t.state = IopThreadState::Ready;
            enqueue_ready(t.tid);
        }
    }
}

// -----------------------------------------------------------------------------
// Round-robin dispatch
// -----------------------------------------------------------------------------
u32 IopThreadManager::schedule_next() {
    while (!ready_.empty()) {
        const u32 tid = ready_.front();
        ready_.erase(ready_.begin());
        IopThread* t = slot_by_tid(tid);
        if (!t || t->state != IopThreadState::Ready) continue;

        current_ = tid;
        t->state = IopThreadState::Running;
        t->switch_seq = ++seq_;

        if (!t->reached_entry) {
            t->reached_entry = true;
            t->pc = t->entry_pc;  // skeleton: first observed PC is the entry
            ++entries_reached_;
            VSR_INFO(IOP, "IOP thread %s entry=0x%06X reached pc=0x%06X",
                     t->name.c_str(), t->entry_pc, t->pc);
        }

        // Skeleton: a module entry runs to completion in this slice. The real
        // hookup steps the interpreter for the thread's quantum and calls
        // exit_thread when the thread returns to its caller.
        exit_thread(tid, 0);
        return tid;
    }
    return 0;
}

u32 IopThreadManager::drain_all() {
    u32 n = 0;
    while (schedule_next() != 0) ++n;
    return n;
}

// -----------------------------------------------------------------------------
// Syscall dispatch (HLE skeleton)
// -----------------------------------------------------------------------------
bool IopThreadManager::dispatch(u32 func, u32 a0, u32 a1, u32 a2, u32 a3,
                                 u32& out_v0) {
    out_v0 = 0;
    switch (func) {
    case IOP_SYS_CREATE_THREAD: {
        // Skeleton ABI: a0=entry/func, a1=priority, a2=stack_size, a3=gp.
        // The real BIOS ABI points a0 at a thread-param struct in RAM; the
        // main-line hookup reads that struct through the Bus instead.
        const u32 tid = create_thread(a0, a3, a2, "", a1);
        out_v0 = tid;
        return true;
    }
    case IOP_SYS_START_THREAD:
        out_v0 = start_thread(a0, a1);
        return true;
    case IOP_SYS_EXIT_THREAD:
        out_v0 = exit_thread(current_, 0);
        return true;
    case IOP_SYS_EXIT_DELETE_THREAD:
        out_v0 = exit_thread(current_, 0);
        return true;
    case IOP_SYS_TERMINATE_THREAD:
        out_v0 = exit_thread(a0, 0);
        return true;
    case IOP_SYS_DELETE_THREAD:
        out_v0 = 0;  // skeleton: no-op; real BIOS only frees Dormant threads
        return true;
    case IOP_SYS_CHANGE_PRIORITY:
        out_v0 = change_thread_priority(a0, a1);
        return true;
    case IOP_SYS_GET_THREAD_ID:
        out_v0 = get_thread_id();
        return true;
    case IOP_SYS_DELAY_THREAD:
        out_v0 = delay_thread(a0);
        return true;
    default:
        return false;
    }
}

u32 IopThreadManager::spawn_entry(u32 entry_pc, u32 gp, u32 stack_size,
                                  const char* name) {
    const u32 tid = create_thread(entry_pc, gp, stack_size, name, 0x4F);
    if (tid == kInvalidHandle) return 0;
    if (start_thread(tid, 0) != 0) {
        exit_thread(tid, 0);
        return 0;
    }
    return tid;
}

// -----------------------------------------------------------------------------
// Introspection
// -----------------------------------------------------------------------------
u32 IopThreadManager::thread_count() const {
    u32 n = 0;
    for (u32 i = 0; i < MAX_THREADS; ++i) {
        if (threads_[i].state != IopThreadState::Inactive) ++n;
    }
    return n;
}

u32 IopThreadManager::exited_count() const {
    u32 n = 0;
    for (u32 i = 0; i < MAX_THREADS; ++i) {
        if (threads_[i].state == IopThreadState::Zombie) ++n;
    }
    return n;
}

} // namespace vsr
