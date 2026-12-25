# Polling and sleeps

**A consumer blocks on the thing it is waiting for. A timeout is a backstop for a
notification that could be missed, never the mechanism.** A fixed sleep whose only
job is to look at a condition again is the thing to remove.

## An app

`poll()` waits for all of it at once: sockets, pipes, the terminal, a timeout and
the window's events (`espix_gfx_event_fd()`), and a signal ends it.

- LVGL's loop (`lv_espix_run()`) sleeps until its next timer or an event. LVGL
  stops its own timers while nothing changes, and the driver stops the pointer's,
  so a still window wakes about once a second, the backstop for a stop asked for
  just before it slept. A change another thread makes under `lv_lock()` wakes it.
- SDL's `SDL_WaitEvent()` sleeps the same way, and `SDL_PushEvent()` wakes it.
- A game that draws every frame takes the events once a frame with
  `espix_gfx_poll_event()`, and needs no wait.

A wait ends on the first 4 ms tick at or after its time, never before it. A
`usleep()` under 20 ms is IDF's, which spins for less than a tick.

## An idle board

What still wakes with nothing to do:

| task | how often | why |
|---|---|---|
| `espix:klog` | 100 ms | a line logged from an interrupt cannot wake it |
| `espix:vnc` | 500 ms, or 250 with a viewer | its `accept()` or read looks for a stop; a change to the screen wakes it |
| `espix:desktop` | 1 s | backstop |
| `usb:dev` | 5 s | backstop for a missed attach |
| `smbd` | 100 ms while a client is connected, else never | libsmb2's timeouts |
| the update check | 15 min | the daily check, and a route that was already up |

## Waits that look again

Each lasts only as long as the operation it is part of:

| where | waits for | every |
|---|---|---|
| `espix_audio.c`, `feed_ex()` and `feed()` | the sink or the ring to take more | 10 ms |
| `espix_audio.c`, `espix_bt.c`: closing a stream | what is queued to play out | 10 ms |
| `espix_bt.c`, `rssi_wait()` | the radio's answer | 10 ms |
| `ssh_transport.c`, `write_all()` | a peer that stopped reading, 15 s at most | a tick |
| `abi_gfx.c`, `win_begin()` | the desktop's copy of a window to finish | a tick |
| `proc.c`, `kill` | a filesystem call, a pipe or the allocator to let go | a tick |

Pauses that are the behaviour asked for are not in it: a failed password's delay,
`sleep`, `top`'s frame, `history`'s pacing, and the back-off after an error.

## What to wake with

- **A task's end**: `espix_task_exit_*`, which the task gives as its last act.
- **A child's end or stop**: notification index 1, which wakes its shell.
- **Records for an app**: a pipe whose writing end is the kernel's
  (`espix_kpipe_*`), which the app polls and reads.
- **A state several parts watch** (Wi-Fi, an address): IDF's default event loop.
  Its handlers may not block, so it is not for a single waiter.
