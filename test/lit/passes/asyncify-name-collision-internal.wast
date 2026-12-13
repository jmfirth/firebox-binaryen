;; Firebox (#HG6): a module's own functions, globals and labels named like
;; Asyncify's keep their meaning. Each moves to a fresh name with its uses (an
;; export keeps its external name), so Asyncify neither collides with it nor
;; takes it for its own: a call to a function named like an intrinsic used to
;; be replaced by the intrinsic, silently, and a branch to a block named like
;; the unwind block's label captured the unwind.

;; RUN: wasm-opt %s --asyncify -S -o - | filecheck %s

;; A module that already exports a name Asyncify gives its own export is
;; refused: it was asyncified already, or it would hand the host its own
;; function as Asyncify's. Running Asyncify on its own output is refused too.
;; RUN: echo '(module (import "env" "sleep" (func $sleep)) (memory 1 1) (func (export "asyncify_get_state") (result i32) (call $sleep) (i32.const 7)))' > %t.export.wat
;; RUN: not wasm-opt %t.export.wat --asyncify -o %t.export.out 2>&1 | filecheck %s --check-prefix=EXPORT
;; RUN: not test -e %t.export.out
;; RUN: wasm-opt %s --asyncify -o %t.once.wasm
;; RUN: not wasm-opt %t.once.wasm --asyncify -o %t.twice.out 2>&1 | filecheck %s --check-prefix=TWICE
;; RUN: not test -e %t.twice.out

;; EXPORT: Fatal: asyncify: the module already exports asyncify_get_state, a name Asyncify gives its own export
;; TWICE: Fatal: asyncify: the module already exports asyncify_start_unwind, a name Asyncify gives its own export

(module
  ;; CHECK:      (import "env" "__asyncify_state" (global $__asyncify_state{{_[0-9]+}} (mut i32)))
  (import "env" "__asyncify_state" (global $__asyncify_state (mut i32)))
  ;; CHECK-NEXT: (import "env" "sleep" (func $sleep))
  (import "env" "sleep" (func $sleep))
  ;; CHECK-NEXT: (global $__asyncify_data{{_[0-9]+}} (mut i32) (i32.const 5))
  (global $__asyncify_data (mut i32) (i32.const 5))
  ;; CHECK-NEXT: (global $asyncify_fake_call_global_i32 (mut i32) (i32.const 9))
  (global $asyncify_fake_call_global_i32 (mut i32) (i32.const 9))
  ;; CHECK-NEXT: (global $__asyncify_state (mut i32) (i32.const 0))
  ;; CHECK-NEXT: (global $__asyncify_data (mut i32) (i32.const 0))
  (memory 1 1)
  ;; CHECK:      (export "main" (func $main))
  ;; CHECK-NEXT: (export "data" (global $__asyncify_data{{_[0-9]+}}))
  (export "data" (global $__asyncify_data))
  ;; CHECK-NEXT: (export "get42" (func $asyncify_get_state{{_[0-9]+}}))
  (export "get42" (func $asyncify_get_state))
  ;; CHECK-NEXT: (export "asyncify_start_unwind" (func $asyncify_start_unwind))
  ;; CHECK-NEXT: (export "asyncify_stop_unwind" (func $asyncify_stop_unwind))
  ;; CHECK-NEXT: (export "asyncify_start_rewind" (func $asyncify_start_rewind))
  ;; CHECK-NEXT: (export "asyncify_stop_rewind" (func $asyncify_stop_rewind))
  ;; CHECK-NEXT: (export "asyncify_get_state" (func $asyncify_get_state))

  ;; CHECK:      (func $asyncify_get_state{{_[0-9]+}} (result i32)
  ;; CHECK-NEXT:  (i32.const 42)
  (func $asyncify_get_state (result i32)
    (i32.const 42)
  )
  ;; CHECK:      (func $__asyncify_get_call_index{{_[0-9]+}}
  ;; CHECK:       (call $sleep)
  (func $__asyncify_get_call_index
    (call $sleep)
  )
  ;; CHECK:      (func $__asyncify_unwind{{_[0-9]+}} (param $0 i32)
  ;; CHECK-NEXT:  (nop)
  (func $__asyncify_unwind (param i32)
    (nop)
  )

  ;; Each call reaches the module's function, the user globals are read and
  ;; written as themselves, and the user's block keeps its branch while the
  ;; unwind goes to a block of a fresh label around the body.
  ;; CHECK:      (func $main (param $x i32) (result i32)
  ;; CHECK:       (block $__asyncify_unwind{{_[0-9]+}} (result i32)
  ;; CHECK:        (block $__asyncify_unwind
  ;; CHECK:         (call $__asyncify_get_call_index{{_[0-9]+}})
  ;; CHECK:         (br $__asyncify_unwind{{_[0-9]+}}
  ;; CHECK:         (call $__asyncify_unwind{{_[0-9]+}}
  ;; CHECK:         (br_if $__asyncify_unwind
  ;; CHECK:         (call $asyncify_get_state{{_[0-9]+}})
  ;; CHECK:         (global.set $__asyncify_data{{_[0-9]+}}
  ;; CHECK:         (global.get $__asyncify_state{{_[0-9]+}})
  ;; CHECK:         (global.get $asyncify_fake_call_global_i32)
  (func $main (export "main") (param $x i32) (result i32)
    (block $__asyncify_unwind
      (call $__asyncify_get_call_index)
      (call $__asyncify_unwind (local.get $x))
      (br_if $__asyncify_unwind (local.get $x))
    )
    (global.set $__asyncify_data (call $asyncify_get_state))
    (i32.add
      (global.get $__asyncify_state)
      (global.get $asyncify_fake_call_global_i32)
    )
  )
)
;; CHECK:      (func $asyncify_get_state (result i32)
;; CHECK-NEXT:  (global.get $__asyncify_state)
