;; Firebox (#HG6): a call to an imported env.asyncify_start_unwind is a call
;; through that import and nothing more. Asyncify recognised its own
;; start_unwind by that name, so such a call would have been taken for the
;; program starting its own unwind. Only Asyncify's own import
;; (asyncify.start_unwind) still means that. Which module's export the loader
;; binds the import to is outside this pass (firebox#RWZ).

;; Only env.sleep may change the state here, so the library's function is an
;; ordinary import that does not.
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-imports@env.sleep -S -o - | filecheck %s

(module
  ;; CHECK:      (import "env" "asyncify_start_unwind" (func $asyncify_start_unwind{{_[0-9]+}} (param i32)))
  (import "env" "asyncify_start_unwind" (func $asyncify_start_unwind (param i32)))
  ;; The asyncify.* import is Asyncify's own: it is replaced by the function
  ;; Asyncify defines.
  ;; CHECK-NOT:  (import "asyncify"
  (import "asyncify" "start_unwind" (func $own_start_unwind (param i32)))
  ;; CHECK:      (import "env" "sleep" (func $sleep))
  (import "env" "sleep" (func $sleep))
  (memory 1 1)

  ;; Not instrumented: the call is left as it was, to the library.
  ;; CHECK:      (func $lib_call{{$}}
  ;; CHECK-NEXT:  (call $asyncify_start_unwind{{_[0-9]+}}
  ;; CHECK-NEXT:   (i32.const 16)
  ;; CHECK-NEXT:  )
  ;; CHECK-NEXT: )
  (func $lib_call (export "lib_call")
    (call $asyncify_start_unwind (i32.const 16))
  )

  ;; Asyncify's own start_unwind now calls the function Asyncify defines.
  ;; CHECK:      (func $own_call{{$}}
  ;; CHECK-NEXT:  (call $asyncify_start_unwind{{$}}
  ;; CHECK-NEXT:   (i32.const 16)
  ;; CHECK-NEXT:  )
  ;; CHECK-NEXT: )
  (func $own_call (export "own_call")
    (call $own_start_unwind (i32.const 16))
  )

  ;; Instrumented for the sleep, which is its only unwind site (call index 0).
  ;; The library call after it gets no call index and no unwind check.
  ;; CHECK:      (func $mixed{{$}}
  ;; CHECK:       (call $sleep)
  ;; CHECK-NEXT:  (if
  ;; CHECK-NEXT:   (i32.eq
  ;; CHECK-NEXT:    (global.get $__asyncify_state)
  ;; CHECK-NEXT:    (i32.const 1)
  ;; CHECK-NEXT:   )
  ;; CHECK-NEXT:   (then
  ;; CHECK-NEXT:    (br $__asyncify_unwind
  ;; CHECK-NEXT:     (i32.const 0)
  ;; CHECK-NOT:   (br $__asyncify_unwind
  ;; CHECK:       (call $asyncify_start_unwind{{_[0-9]+}}
  ;; CHECK-NEXT:   (i32.const 16)
  ;; CHECK-NEXT:  )
  ;; CHECK-NOT:   (br $__asyncify_unwind
  ;; CHECK:      (func $asyncify_start_unwind (param $0 i32)
  (func $mixed (export "mixed")
    (call $sleep)
    (call $asyncify_start_unwind (i32.const 16))
  )
)
