;; Firebox (#HG6): a program that imports an asyncified shared library's
;; exported control functions (libtool's -dlpreopen table takes the address of
;; every function a library exports) holds imports under Asyncify's own names.
;; Asyncify used to abort adding its functions ("Module::addFunction:
;; asyncify_start_unwind already exists"). The imports now move to fresh
;; internal names, keeping their module and base, and every use follows them.
;; Asyncify's functions and exports keep the canonical names.

;; RUN: wasm-opt %s --asyncify -S -o - | filecheck %s

(module
  ;; CHECK:      (import "env" "asyncify_start_unwind" (func $asyncify_start_unwind{{_[0-9]+}} (param i32)))
  (import "env" "asyncify_start_unwind" (func $asyncify_start_unwind (param i32)))
  ;; CHECK-NEXT: (import "env" "asyncify_stop_unwind" (func $asyncify_stop_unwind{{_[0-9]+}}))
  (import "env" "asyncify_stop_unwind" (func $asyncify_stop_unwind))
  ;; CHECK-NEXT: (import "env" "asyncify_start_rewind" (func $asyncify_start_rewind{{_[0-9]+}} (param i32)))
  (import "env" "asyncify_start_rewind" (func $asyncify_start_rewind (param i32)))
  ;; CHECK-NEXT: (import "env" "asyncify_stop_rewind" (func $asyncify_stop_rewind{{_[0-9]+}}))
  (import "env" "asyncify_stop_rewind" (func $asyncify_stop_rewind))
  ;; CHECK-NEXT: (import "env" "asyncify_get_state" (func $asyncify_get_state{{_[0-9]+}} (result i32)))
  (import "env" "asyncify_get_state" (func $asyncify_get_state (result i32)))
  ;; CHECK-NEXT: (import "env" "sleep" (func $sleep))
  (import "env" "sleep" (func $sleep))
  (memory 1 1)
  (table 8 funcref)
  ;; The preload table's entries still name the library's functions.
  ;; CHECK:      (elem $0 (i32.const 1) $asyncify_start_unwind{{_[0-9]+}} $asyncify_stop_unwind{{_[0-9]+}} $asyncify_start_rewind{{_[0-9]+}} $asyncify_stop_rewind{{_[0-9]+}} $asyncify_get_state{{_[0-9]+}})
  (elem (i32.const 1) $asyncify_start_unwind $asyncify_stop_unwind $asyncify_start_rewind $asyncify_stop_rewind $asyncify_get_state)
  ;; CHECK:      (export "main" (func $main))
  ;; CHECK-NEXT: (export "asyncify_start_unwind" (func $asyncify_start_unwind))
  ;; CHECK-NEXT: (export "asyncify_stop_unwind" (func $asyncify_stop_unwind))
  ;; CHECK-NEXT: (export "asyncify_start_rewind" (func $asyncify_start_rewind))
  ;; CHECK-NEXT: (export "asyncify_stop_rewind" (func $asyncify_stop_rewind))
  ;; CHECK-NEXT: (export "asyncify_get_state" (func $asyncify_get_state))
  ;; CHECK:      (func $main
  ;; CHECK:       (call $sleep)
  ;; CHECK:       (br $__asyncify_unwind
  (func $main (export "main")
    (call $sleep)
  )
)
;; Asyncify's own functions are defined under the canonical names, and set
;; Asyncify's state rather than calling the library.
;; CHECK:      (func $asyncify_start_unwind (param $0 i32)
;; CHECK-NEXT:  (global.set $__asyncify_state
;; CHECK-NEXT:   (i32.const 1)
;; CHECK:      (func $asyncify_stop_unwind
;; CHECK-NEXT:  (global.set $__asyncify_state
;; CHECK-NEXT:   (i32.const 0)
;; CHECK:      (func $asyncify_start_rewind (param $0 i32)
;; CHECK-NEXT:  (global.set $__asyncify_state
;; CHECK-NEXT:   (i32.const 2)
;; CHECK:      (func $asyncify_stop_rewind
;; CHECK-NEXT:  (global.set $__asyncify_state
;; CHECK-NEXT:   (i32.const 0)
;; CHECK:      (func $asyncify_get_state (result i32)
;; CHECK-NEXT:  (global.get $__asyncify_state)
