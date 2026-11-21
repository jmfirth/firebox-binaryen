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

;; A key given twice with different values is refused (only the last would be
;; used); the same value twice is accepted.
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-memory@misspelled --pass-arg=asyncify-memory@memory -o %t.rep.wasm 2>&1 | filecheck %s --check-prefix=REPEAT
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-memory@memory --pass-arg=asyncify-memory@memory -S -o - | filecheck %s --check-prefix=MEMOK

;; A numeric value is a whole decimal number, not its leading digits.
;; RUN: not wasm-opt %s --enable-multimemory --asyncify --pass-arg=asyncify-in-secondary-memory --pass-arg=asyncify-secondary-memory-size@2typo -o %t.num.wasm 2>&1 | filecheck %s --check-prefix=NUMERIC
;; RUN: not wasm-opt %s --limit-segments=5x -o %t.num2.wasm 2>&1 | filecheck %s --check-prefix=NUMERIC2
;; RUN: wasm-opt %s --enable-multimemory --asyncify --pass-arg=asyncify-in-secondary-memory --pass-arg=asyncify-secondary-memory-size@2 -S -o - | filecheck %s --check-prefix=MEMOK

;; A flag's value is refused rather than discarded; the bare flag and @1 are
;; the flag.
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-polls@0 -o %t.flag.wasm 2>&1 | filecheck %s --check-prefix=FLAGVAL
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-ignore-imports@wasix_32v1.proc_fork -o %t.flag2.wasm 2>&1 | filecheck %s --check-prefix=IGNOREVAL
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-polls@1 -S -o - | filecheck %s --check-prefix=READ
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-ignore-imports -S -o - | filecheck %s --check-prefix=MEMOK

;; A function-parallel pass reads its arguments even when the module has no
;; defined function for it to run on.
;; RUN: echo '(module (import "env" "f" (func (param i32))))' > %t.nofunc.wat
;; RUN: wasm-opt %t.nofunc.wat -O2 --pass-arg=optimize-instructions-never-fold-or-reorder --pass-arg=remove-unused-brs-never-unconditionalize -o %t.nofunc.wasm

;; A file a pass writes is not written, or overwritten, by a refused
;; invocation, whether the refusal comes after the passes or inside one; an
;; accepted invocation writes it.
;; RUN: echo SENTINEL > %t.map
;; RUN: not wasm-opt %s --symbolmap=%t.map --asyncify --pass-arg=asyncify-firebox-signal-pollz -o %t.sym.wasm
;; RUN: filecheck %s --check-prefix=SENTINEL < %t.map
;; RUN: not wasm-opt %s --symbolmap=%t.map --asyncify --pass-arg=asyncify-memory@nosuch -o %t.sym.wasm
;; RUN: filecheck %s --check-prefix=SENTINEL < %t.map
;; RUN: wasm-opt %s --symbolmap=%t.map --asyncify -o %t.sym.wasm
;; RUN: filecheck %s --check-prefix=SYMMAP < %t.map

;; Two spellings of one file name one output, and a symlink's referent is
;; written, not the link replaced.
;; RUN: rm -rf %t.dir && mkdir %t.dir && cd %t.dir && wasm-opt %s --symbolmap=map --symbolmap=./map --asyncify -o out.wasm
;; RUN: filecheck %s --check-prefix=SYMMAP < %t.dir/map
;; RUN: echo SENTINEL > %t.dir/referent && ln -s referent %t.dir/link
;; RUN: wasm-opt %s --symbolmap=%t.dir/link --asyncify -o %t.dir/out.wasm
;; RUN: test -L %t.dir/link
;; RUN: filecheck %s --check-prefix=SYMMAP < %t.dir/referent

;; Nor does a refused invocation write to stdout; an accepted one prints.
;; RUN: not wasm-opt %s --print --pass-arg=asyncify-firebox-signal-pollz -o %t.print.wasm > %t.print.out
;; RUN: not test -s %t.print.out
;; RUN: wasm-opt %s --print -o %t.print.wasm | filecheck %s --check-prefix=MEMOK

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
;; REPEAT: --pass-arg=asyncify-memory was given twice with different values (misspelled and memory)
;; NUMERIC: asyncify-secondary-memory-size@2typo: the value must be a decimal number
;; NUMERIC2: limit-segments@5x: the value must be a decimal number
;; FLAGVAL: pass argument value(s) given to flag(s): asyncify-firebox-signal-polls@0
;; IGNOREVAL: pass argument value(s) given to flag(s): asyncify-ignore-imports@wasix_32v1.proc_fork
;; SENTINEL: SENTINEL
;; SYMMAP: spin

(module
  (import "wasix_32v1" "__fbx_signal_poll" (func $legacy (result i32)))
  (memory (export "memory") 1)
  (func $spin (export "spin") (param $repeat i32)
    (loop $again
      (br_if $again (local.get $repeat)))))
