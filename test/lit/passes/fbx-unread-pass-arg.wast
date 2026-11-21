;; Firebox #Q9M: wasm-opt refuses a pass argument that no pass read, instead of
;; exiting 0 with output that silently lacks the requested transform. Nothing
;; is written by a refused invocation.

;; A pass argument the pass reads is accepted.
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=READ

;; A misspelled opt-in is refused, before any output is written.
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-pollz -o %t.typo.wasm 2>&1 | filecheck %s --check-prefix=TYPO
;; RUN: not test -e %t.typo.wasm

;; ... and before the wrappers, which describe the module before the passes.
;; (lit rewrites the name of the wasm2c tool, so only the spec wrapper is
;; spelled here; the wasm2c wrapper is written at the same point.)
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-pollz --emit-spec-wrapper=%t.typo.js -o %t.typo2.wasm 2>&1 | filecheck %s --check-prefix=TYPO
;; RUN: not test -e %t.typo.js
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-polls --emit-spec-wrapper=%t.ok.js -o %t.ok.wasm
;; RUN: test -e %t.ok.js

;; A real opt-in for a pass that did not run is refused too.
;; RUN: not wasm-opt %s -O1 --pass-arg=asyncify-firebox-signal-polls -o %t.unrun.wasm 2>&1 | filecheck %s --check-prefix=IDLE
;; RUN: not test -e %t.unrun.wasm

;; A pass reads its arguments before deciding the module gives it nothing to
;; do (this module has no table for Directize to optimize).
;; RUN: wasm-opt %s --directize --pass-arg=directize-initial-contents-immutable -S -o - | filecheck %s --check-prefix=EARLY

;; An instance argument its pass never reads is refused, in both spellings.
;; RUN: not wasm-opt %s --asyncify=asyncify-firebox-signal-polls -o %t.inst.wasm 2>&1 | filecheck %s --check-prefix=INST
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify@asyncify-firebox-signal-polls -o %t.inst2.wasm 2>&1 | filecheck %s --check-prefix=INST
;; RUN: not test -e %t.inst.wasm

;; So is the instance argument of a skipped pass; a read one is accepted.
;; RUN: not wasm-opt %s --remove-exports --pass-arg=remove-exports@spin --skip-pass=remove-exports -o %t.skip.wasm 2>&1 | filecheck %s --check-prefix=SKIP
;; RUN: wasm-opt %s --remove-exports=spin -S -o - | filecheck %s --check-prefix=INSTREAD

;; A value the pass would ignore is refused.
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-memory@misspelled -o %t.mem.wasm 2>&1 | filecheck %s --check-prefix=MEM
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-removelist@a --pass-arg=asyncify-blacklist@b -o %t.rl.wasm 2>&1 | filecheck %s --check-prefix=LEGACY
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-secondary-memory-size@2 -o %t.sm.wasm 2>&1 | filecheck %s --check-prefix=SECSIZE
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-memory@memory -S -o - | filecheck %s --check-prefix=MEMOK

;; Every unread key is named, sorted.
;; RUN: not wasm-opt %s --asyncify --pass-arg=zz-unread --pass-arg=aa-unread -o %t.two.wasm 2>&1 | filecheck %s --check-prefix=TWO

;; EARLY: (func $spin
;; READ: (import "wasix_32v1" "__fbx_signal_poll_asyncify"
;; TYPO: unknown or unused pass argument(s): asyncify-firebox-signal-pollz
;; IDLE: unknown or unused pass argument(s): asyncify-firebox-signal-polls
;; INST: unknown or unused pass argument(s): asyncify=asyncify-firebox-signal-polls
;; SKIP: unknown or unused pass argument(s): remove-exports=spin
;; INSTREAD-NOT: (export "spin"
;; MEM: asyncify-memory@misspelled names no memory of this module
;; LEGACY: asyncify-removelist and its old name asyncify-blacklist were both given
;; SECSIZE: asyncify-secondary-memory-size applies only with asyncify-in-secondary-memory
;; MEMOK: (func $spin
;; TWO: unknown or unused pass argument(s): aa-unread, zz-unread

(module
  (import "wasix_32v1" "__fbx_signal_poll" (func $legacy (result i32)))
  (memory (export "memory") 1)
  (func $spin (export "spin") (param $repeat i32)
    (loop $again
      (br_if $again (local.get $repeat)))))
