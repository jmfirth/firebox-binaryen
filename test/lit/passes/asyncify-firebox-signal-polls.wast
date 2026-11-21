;; RUN: wasm-opt %s --asyncify -S -o - | filecheck %s --check-prefix=DEFAULT
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=POLLED
;; RUN: not wasm-opt %s --asyncify --pass-arg=asyncify-firebox-signal-polls --pass-arg=asyncify-imports@wasix_32v1.__fbx_signal_poll -o %t 2>&1 | filecheck %s --check-prefix=REFUSE

;; DEFAULT-NOT: __fbx_signal_poll_asyncify
;; DEFAULT: (loop
;; DEFAULT-NOT: __fbx_signal_poll_asyncify
;; POLLED: (import "wasix_32v1" "__fbx_signal_poll_asyncify"
;; POLLED: (loop
;; POLLED: (i32.le_s
;; POLLED: (call $__fbx_signal_poll_asyncify)
;; POLLED: (global.get $__asyncify_state)
;; REFUSE: asyncify-firebox-signal-polls requires whole-module Asyncify

(module
  (import "wasix_32v1" "__fbx_signal_poll" (func $legacy (result i32)))
  (memory 1)
  (func $spin (export "spin") (param $repeat i32)
    (loop $again
      (br_if $again (local.get $repeat)))))
