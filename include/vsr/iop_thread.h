// =============================================================================
//  VESPERA PS2 EMULATOR -- IOP side minimal thread manager (HLE skeleton)
//  File: include/vsr/iop_thread.h
//
//  Scope (task G1):
//    * fixed thread table (max 64) + FIFO ready queue + round-robin dispatch
//    * skeletons for the IOPOS threadman syscalls: CreateThread / StartThread /
//      ExitThread / ChangeThreadPriority / DelayThread / GetThreadId
//    * spawn_entry(): one thread per IRX module entry; each thread records its
//      reached PC and auto-exits once drained.
//
//  This unit does not touch the interpreter, IOP RAM or the Bus itself. The main
//  line wires real register/PC save-restore and MIPS stepping on top of it.
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <string>
#include <vector>

namespace vsr {

// IOPOS threadman syscall numbers (ps2tek kernel table; EE and IOP share the
// same IOPOS lineage, and this project mirrors the same numbering in ee.cpp).
// The IOP BIOS dispatches these through its syscall jump table; the HLE
// skeleton keeps the same numbers so a later main-line hookup maps them 1:1.
enum IopThreadSyscall : u32 {
    IOP_SYS_CREATE_THREAD      = 0x20,
    IOP_SYS_DELETE_THREAD      = 0x21,
    IOP_SYS_START_THREAD       = 0x22,
    IOP_SYS_EXIT_THREAD        = 0x23,
    IOP_SYS_EXIT_DELETE_THREAD = 0x24,
    IOP_SYS_TERMINATE_THREAD   = 0x25,
    IOP_SYS_CHANGE_PRIORITY     = 0x29,
    IOP_SYS_GET_THREAD_ID      = 0x2F,
    IOP_SYS_DELAY_THREAD       = 0x32,  // SleepThread / DelayThread
};

// Status values follow ps2sdk THS_*; Zombie replaces THS_DORMANT for a thread
// that already ran once and exited, so its record stays inspectable.
enum class IopThreadState : u8 {
    Inactive = 0,   // slot unused
    Dormant  = 1,   // created but not started
    Ready    = 2,
    Running  = 3,
    Waiting  = 4,    // blocked: DelayThread / semaphore / eventflag
    Zombie   = 5,   // exited; slot still records the run
};

struct IopThread {
    u32   tid         = 0;
    std::string name;
    u32   entry_pc    = 0;   // entry point passed to the thread
    u32   gp          = 0;   // GP value seeded for the entry
    u32   stack_top   = 0;   // stack top written by the main-line allocator
    u32   stack_size  = 0;
    u32   priority    = 0x4F;
    u32   pc          = 0;   // last PC observed by the interpreter
    IopThreadState state = IopThreadState::Inactive;
    u32   gpr[32]     = {};  // saved register snapshot (skeleton)
    u32   delay_ticks = 0;   // remaining DelayThread ticks before re-Ready
    u32   exit_code   = 0;
    bool  reached_entry = false;
    u64   spawn_seq   = 0;
    u64   switch_seq  = 0;
};

class IopThreadManager {
public:
    static constexpr u32 MAX_THREADS = 64;

    IopThreadManager();
    void reset();

    // Syscall dispatch. func = $v1 syscall number; a0..a3 = argument registers.
    // Returns true when recognized; out_v0 carries the v0 result.
    bool dispatch(u32 func, u32 a0, u32 a1, u32 a2, u32 a3, u32& out_v0);

    // Create + Start in one call. Returns the thread id, 0 on failure.
    u32 spawn_entry(u32 entry_pc, u32 gp, u32 stack_size, const char* name);

    // Round-robin: take the head of the Ready queue, mark it Running, record the
    // reached PC, emit the "IOP thread <name> entry=.. reached pc=.." line, then
    // let it auto-exit (skeleton: one slice per entry). Returns tid, 0 if empty.
    u32 schedule_next();

    // Drain every Ready thread. Returns how many threads ran.
    u32 drain_all();

    // One tick: countdown Waiting threads off DelayThread, then re-enqueue them.
    void tick();

    // ---- introspection (probe / diagnostics) ----
    u32 current_tid() const { return current_; }
    const IopThread* current() const;
    const IopThread* get(u32 tid) const;
    const IopThread* find_by_name(const char* name) const;
    u32 thread_count() const;
    u32 ready_count() const { return static_cast<u32>(ready_.size()); }
    u32 entries_reached() const { return entries_reached_; }
    u32 exited_count() const;
    const IopThread* thread_array() const { return threads_; }

    // Skeleton entry points used by dispatch (also handy for the main line).
    u32 create_thread(u32 entry_pc, u32 gp, u32 stack_size, const char* name, u32 priority);
    u32 start_thread(u32 tid, u32 arg);
    u32 exit_thread(u32 tid, u32 exit_code);
    u32 change_thread_priority(u32 tid, u32 priority);
    u32 delay_thread(u32 ticks);
    u32 get_thread_id() const;

private:
    IopThread* find_free_slot();
    IopThread* slot_by_tid(u32 tid);
    void enqueue_ready(u32 tid);
    void remove_ready(u32 tid);

    IopThread threads_[MAX_THREADS];
    std::vector<u32> ready_;
    u32 current_ = 0;
    u32 next_tid_ = 1;
    u32 entries_reached_ = 0;
    u64 seq_ = 0;
};

} // namespace vsr
