;; Firebox (#HG6): an Asyncify list that names a module's function by a name
;; Asyncify reserves still means that function after Asyncify moves it to a
;; fresh name. A plain name follows the rename. A wildcard pattern that the
;; rename would make select differently is refused. Without the mapping, the
;; list entry silently matched nothing (a "non-existing function name"
;; warning) and the function went uninstrumented, or instrumented, against
;; what the list said.

;; The onlylist instruments the module's asyncify_get_state, and not $bar.
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-onlylist@asyncify_get_state,foo -S -o %t.only.wat 2> %t.only.err
;; RUN: filecheck %s --check-prefix=ONLY < %t.only.wat
;; RUN: not grep warning %t.only.err

;; The removelist leaves the module's asyncify_get_state uninstrumented,
;; though it calls an import that may change the state.
;; RUN: wasm-opt %s --asyncify --pass-arg=asyncify-removelist@asyncify_get_state -S -o %t.remove.wat 2> %t.remove.err
;; RUN: filecheck %s --check-prefix=REMOVE < %t.remove.wat
;; RUN: not grep warning %t.remove.err

;; A pattern that selects the old name but not the fresh one is refused.
;; RUN: not wasm-opt %s --asyncify '--pass-arg=asyncify-onlylist@*_state,foo' -o %t.pattern.out 2>&1 | filecheck %s --check-prefix=PATTERN
;; RUN: not test -e %t.pattern.out

;; A pattern that selects both names alike is unaffected by the rename.
;; RUN: wasm-opt %s --asyncify '--pass-arg=asyncify-onlylist@asyncify_get_*,foo' -S -o - | filecheck %s --check-prefix=ONLY

;; ONLY:      (func $asyncify_get_state{{_[0-9]+}} (result i32)
;; ONLY-NOT:  (func $foo
;; ONLY:       (global.get $__asyncify_state)
;; ONLY:      (func $foo (result i32)
;; ONLY:      (func $bar{{$}}
;; ONLY-NEXT:  (call $sleep)
;; ONLY-NEXT: )

;; REMOVE:      (func $asyncify_get_state{{_[0-9]+}} (result i32)
;; REMOVE-NOT:  __asyncify_state
;; REMOVE:      (func $foo (result i32)

;; PATTERN: Fatal: asyncify: the onlylist pattern '*_state' would select the module's function asyncify_get_state differently once it is renamed

(module
  (import "env" "sleep" (func $sleep))
  (memory 1 1)
  (func $asyncify_get_state (result i32)
    (local $x i32)
    (local.set $x (i32.const 7))
    (call $sleep)
    (local.get $x)
  )
  (func $foo (export "foo") (result i32)
    (call $asyncify_get_state)
  )
  (func $bar (export "bar")
    (call $sleep)
  )
)
