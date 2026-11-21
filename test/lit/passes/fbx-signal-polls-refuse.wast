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

;; The positive control: the WASIX import of the module's width and a loop.
;; RUN: echo '(module (import "wasix_64v1" "__fbx_signal_poll" (func (result i32))) (memory i64 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.ok64.wat
;; RUN: wasm-opt %t.ok64.wat --enable-memory64 --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=OK64

;; ENV: the module imports env.__fbx_signal_poll, not the WASIX host poll
;; NONE: the module does not import wasix_32v1/wasix_64v1.__fbx_signal_poll () -> i32
;; SIG: wasix_32v1.__fbx_signal_poll is not () -> i32
;; NOLOOP: the module has no loop, so no rewindable poll can be inserted
;; OK64: (import "wasix_64v1" "__fbx_signal_poll_asyncify"

(module
  (import "wasix_32v1" "__fbx_signal_poll" (func $poll (result i32)))
  (memory 1)
  (func $f (result i32) (call $poll)))
