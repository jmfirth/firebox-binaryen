;; Firebox #Q9M: wasm-opt refuses a --pass-arg that no pass that ran reads,
;; instead of exiting 0 with output that silently lacks the requested
;; transform.

;; A pass argument the pass reads is accepted.
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=READ

;; A misspelled opt-in is refused, before any output is written.
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-pollz -o %t.typo.wasm 2>&1 | filecheck %s --check-prefix=TYPO
;; RUN: not test -e %t.typo.wasm

;; A real opt-in for a pass that did not run is refused too.
;; RUN: not wasm-opt %s -O1 --pass-arg=asyncify-firebox-signal-polls -o %t.unrun.wasm 2>&1 | filecheck %s --check-prefix=IDLE
;; RUN: not test -e %t.unrun.wasm

;; A known argument of a pass that ran is accepted even when that pass returns
;; before reading it (this module has no table for Directize to optimize).
;; RUN: wasm-opt %s --directize --pass-arg=directize-initial-contents-immutable -S -o - | filecheck %s --check-prefix=EARLY

;; Every unread key is named, sorted.
;; RUN: not wasm-opt %s --asyncify --pass-arg=zz-unread --pass-arg=aa-unread -o %t.two.wasm 2>&1 | filecheck %s --check-prefix=TWO

;; EARLY: (func $spin
;; READ: (import "wasix_32v1" "__fbx_signal_poll_asyncify"
;; TYPO: unknown or unused pass argument(s): asyncify-firebox-signal-pollz
;; IDLE: unknown or unused pass argument(s): asyncify-firebox-signal-polls
;; TWO: unknown or unused pass argument(s): aa-unread, zz-unread

(module
  (import "wasix_32v1" "__fbx_signal_poll" (func $legacy (result i32)))
  (memory 1)
  (func $spin (export "spin") (param $repeat i32)
    (loop $again
      (br_if $again (local.get $repeat)))))
