;; Firebox: asyncify-firebox-signal-polls never succeeds having inserted no
;; poll. Each module below gives it nothing to insert, and each is refused with
;; nothing written.

;; RUN: echo '(module (import "env" "__fbx_signal_poll" (func (result i32))) (memory 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.env.wat
;; RUN: not wasm-opt %t.env.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.env.out 2>&1 | filecheck %s --check-prefix=ENV
;; RUN: not test -e %t.env.out

;; RUN: echo '(module (memory 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.none.wat
;; RUN: not wasm-opt %t.none.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.none.out 2>&1 | filecheck %s --check-prefix=NONE

;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (param i32) (result i32))) (memory 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.sig.wat
;; RUN: not wasm-opt %t.sig.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.sig.out 2>&1 | filecheck %s --check-prefix=SIG

;; This module (the test itself) imports the WASIX poll but has no loop.
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.noloop.out 2>&1 | filecheck %s --check-prefix=NOLOOP
;; RUN: not test -e %t.noloop.out

;; The poll's namespace is the width of the module's one memory: a crossed
;; width, no memory, or two memories are refused.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory i64 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.x32.wat
;; RUN: not wasm-opt %t.x32.wat --enable-memory64 --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.x32.out 2>&1 | filecheck %s --check-prefix=X32
;; RUN: not test -e %t.x32.out
;; RUN: echo '(module (import "wasix_64v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.x64.wat
;; RUN: not wasm-opt %t.x64.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.x64.out 2>&1 | filecheck %s --check-prefix=X64
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.nomem.wat
;; RUN: not wasm-opt %t.nomem.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.nomem.out 2>&1 | filecheck %s --check-prefix=NOMEM
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory $a 1) (memory $b 1) (export "memory" (memory $a)) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.two.wat
;; RUN: not wasm-opt %t.two.wat --enable-multimemory --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.two.out 2>&1 | filecheck %s --check-prefix=TWOMEM

;; The final bytes are certified, not the insertion: a module whose only loop
;; is dead code loses it to -O2 and is refused; without optimization, and with
;; a live loop, it is accepted.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (export "memory" (memory 0)) (func $dead (param i32) (loop $l (br_if $l (local.get 0)))) (func (export "live") (result i32) (i32.const 7)))' > %t.dead.wat
;; RUN: not wasm-opt %t.dead.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -o %t.dead.out 2>&1 | filecheck %s --check-prefix=DEAD
;; RUN: not test -e %t.dead.out
;; RUN: wasm-opt %t.dead.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=OK32
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (export "memory" (memory 0)) (func (export "spin") (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.live.wat
;; RUN: wasm-opt %t.live.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -S -o - | filecheck %s --check-prefix=OK32

;; A module that already imports the rewindable poll is refused, even when a
;; re-export would keep that import after -O2 removes the only loop.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (import "wasix_32v1" "__fbx_signal_poll_asyncify" (func $pa (result i32))) (memory 1) (export "memory" (memory 0)) (export "keep" (func $pa)) (func $dead (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.pre.wat
;; RUN: not wasm-opt %t.pre.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -o %t.pre.out 2>&1 | filecheck %s --check-prefix=PREEXIST
;; RUN: not test -e %t.pre.out

;; The positive control: the WASIX import of the module's width and a loop.
;; RUN: echo '(module (import "wasix_64v1" "__fbx_signal_poll" (func (result i32))) (memory i64 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.ok64.wat
;; RUN: wasm-opt %t.ok64.wat --enable-memory64 --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=OK64

;; ENV: the module imports env.__fbx_signal_poll, not the WASIX host poll
;; NONE: the module does not import wasix_32v1/wasix_64v1.__fbx_signal_poll () -> i32
;; SIG: wasix_32v1.__fbx_signal_poll is not () -> i32
;; NOLOOP: the module has no loop, so no rewindable poll can be inserted
;; OK64: (import "wasix_64v1" "__fbx_signal_poll_asyncify"
;; X32: the module imports wasix_32v1.__fbx_signal_poll, but its memory is i64, whose poll is wasix_64v1.__fbx_signal_poll
;; X64: the module imports wasix_64v1.__fbx_signal_poll, but its memory is i32, whose poll is wasix_32v1.__fbx_signal_poll
;; NOMEM: the module has 0 memories
;; TWOMEM: the module has 2 memories
;; DEAD: the output contains no rewindable poll; the passes after the insertion removed every polled loop
;; PREEXIST: the module already imports wasix_32v1.__fbx_signal_poll_asyncify, so the polls this pass inserts could not be told apart from it
;; OK32: (import "wasix_32v1" "__fbx_signal_poll_asyncify"

(module
  (import "wasix_32v1" "__fbx_signal_poll" (func $poll (result i32)))
  (memory 1)
  (func $f (result i32) (call $poll)))
