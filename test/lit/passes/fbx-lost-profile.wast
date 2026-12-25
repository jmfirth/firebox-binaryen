;; Firebox (#2VC): called as fbx-transform, as the compiler driver does after a
;; link, the tool refuses a program that has profile counters and nothing that
;; writes them, and writes no output. Everything else passes.

;; RUN: ln -sf $(which wasm-opt) %T/fbx-transform

;; RUN: echo '(module (memory $m 1) (data $__llvm_prf_cnts (i32.const 0) "a") (data $__llvm_prf_data (i32.const 8) "b"))' > %t.lost.wat
;; RUN: rm -f %t.lost.out
;; RUN: not %T/fbx-transform %t.lost.wat --asyncify -o %t.lost.out 2>&1 | filecheck %s --check-prefix=LOST
;; RUN: not test -e %t.lost.out

;; With the runtime it is let through at 32 bits and refused at 64.
;; RUN: echo '(module (memory $m 1) (data $__llvm_prf_cnts (i32.const 0) "a") (data $__llvm_prf_data (i32.const 8) "b") (func $__llvm_profile_initialize))' > %t.runtime.wat
;; RUN: %T/fbx-transform %t.runtime.wat --asyncify -o %t.runtime.out
;; RUN: echo '(module (memory $m i64 1) (data $__llvm_prf_cnts (i64.const 0) "a") (data $__llvm_prf_data (i64.const 8) "b") (func $__llvm_profile_initialize))' > %t.64.wat
;; RUN: not %T/fbx-transform %t.64.wat --enable-memory64 --asyncify -o %t.64.out 2>&1 | filecheck %s --check-prefix=LOST

;; A --coverage program, an ordinary one, one without names, and the same
;; module under the name wasm-opt.
;; RUN: echo '(module (memory $m 1) (data $.data (i32.const 0) "a") (func $llvm_gcov_init))' > %t.cov.wat
;; RUN: %T/fbx-transform %t.cov.wat --asyncify -o %t.cov.out
;; RUN: echo '(module (memory 1) (data (i32.const 0) "a") (data (i32.const 8) "b"))' > %t.plain.wat
;; RUN: %T/fbx-transform %t.plain.wat --asyncify -o %t.plain.out
;; RUN: wasm-opt %t.lost.wat --asyncify -o %t.opt.out

;; LOST: Fatal: -fprofile-instr-generate and -fprofile-generate do not work on this target yet
