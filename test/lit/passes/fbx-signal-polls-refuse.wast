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

;; The poll's namespace is the width of the module's one memory: a crossed
;; width, no memory, or two memories are refused.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory i64 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.x32.wat
;; RUN: not wasm-opt %t.x32.wat --enable-memory64 --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.x32.out 2>&1 | filecheck %s --check-prefix=X32
;; RUN: not test -e %t.x32.out
;; RUN: echo '(module (import "wasix_64v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.x64.wat
;; RUN: not wasm-opt %t.x64.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.x64.out 2>&1 | filecheck %s --check-prefix=X64
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.nomem.wat
;; RUN: not wasm-opt %t.nomem.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.nomem.out 2>&1 | filecheck %s --check-prefix=NOMEM
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory $a 1) (memory $b 1) (export "memory" (memory $a)) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.two.wat
;; RUN: not wasm-opt %t.two.wat --enable-multimemory --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.two.out 2>&1 | filecheck %s --check-prefix=TWOMEM

;; The final bytes are certified, not the insertion: a module whose only loop
;; is dead code loses it to -O2 and is refused; without optimization, and with
;; a live loop, it is accepted.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (export "memory" (memory 0)) (func $dead (param i32) (loop $l (br_if $l (local.get 0)))) (func (export "live") (result i32) (i32.const 7)))' > %t.dead.wat
;; RUN: not wasm-opt %t.dead.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -o %t.dead.out 2>&1 | filecheck %s --check-prefix=DEAD
;; RUN: not test -e %t.dead.out
;; RUN: wasm-opt %t.dead.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=OK32
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (export "memory" (memory 0)) (func (export "spin") (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.live.wat
;; RUN: wasm-opt %t.live.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -S -o - | filecheck %s --check-prefix=OK32

;; A module that already imports the rewindable poll is refused, even when a
;; re-export would keep that import after -O2 removes the only loop.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (import "wasix_32v1" "__fbx_signal_poll_asyncify" (func $pa (result i32))) (memory 1) (export "memory" (memory 0)) (export "keep" (func $pa)) (func $dead (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.pre.wat
;; RUN: not wasm-opt %t.pre.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -o %t.pre.out 2>&1 | filecheck %s --check-prefix=PREEXIST
;; RUN: not test -e %t.pre.out

;; A tail call iterates with no loop, so no loop poll bounds it: every form is
;; refused. So is a module that imports Asyncify's own controls, which could
;; change its state during normal execution.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (func $spin (return_call $spin)) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.tc.wat
;; RUN: not wasm-opt %t.tc.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.tc.out 2>&1 | filecheck %s --check-prefix=TAIL
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (type $t (func)) (table 1 funcref) (func $spin (return_call_indirect (type $t) (i32.const 0))) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.tci.wat
;; RUN: not wasm-opt %t.tci.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.tci.out 2>&1 | filecheck %s --check-prefix=TAIL
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (type $t (func)) (elem declare func $spin) (func $spin (type $t) (return_call_ref $t (ref.func $spin))) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.tcr.wat
;; RUN: not wasm-opt %t.tcr.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -o %t.tcr.out 2>&1 | filecheck %s --check-prefix=TAIL
;; RUN: not test -e %t.tcr.out
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (import "asyncify" "start_unwind" (func (param i32))) (memory 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.asy.wat
;; RUN: not wasm-opt %t.asy.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.asy.out 2>&1 | filecheck %s --check-prefix=ASYIMP

;; With polls, asyncify-export-globals is refused: it would export Asyncify's
;; state, which the certificate reads as zero.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.eg.wat
;; RUN: not wasm-opt %t.eg.wat --asyncify --pass-arg=asyncify-firebox-signal-polls --pass-arg=asyncify-export-globals -o %t.eg.out 2>&1 | filecheck %s --check-prefix=EXPGLOB
;; Only wasm-opt certifies what it writes; every other tool refuses the
;; request, and writes nothing.
;; RUN: echo '[]' > %t.graph.json
;; RUN: not wasm-metadce %t.live.wat --graph-file %t.graph.json --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -o %t.md.out 2>&1 | filecheck %s --check-prefix=UNCERT
;; RUN: not test -e %t.md.out
;; RUN: not wasm2js %t.live.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -o %t.js.out 2>&1 | filecheck %s --check-prefix=UNCERT
;; RUN: not test -e %t.js.out
;; RUN: not test -e %t.eg.out

;; Recursion iterates with no loop: a function on a cycle of direct calls, and
;; one an indirect call can reach, poll at their entry, and a module whose only
;; iteration is recursion is accepted.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (func $fib (param $n i32) (result i32) (if (result i32) (i32.lt_s (local.get $n) (i32.const 2)) (then (local.get $n)) (else (i32.add (call $fib (i32.sub (local.get $n) (i32.const 1))) (call $fib (i32.sub (local.get $n) (i32.const 2))))))))' > %t.rec.wat
;; RUN: wasm-opt %t.rec.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=REC
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (type $t (func (param i32))) (table 1 funcref) (elem (i32.const 0) $walk) (func $walk (type $t) (param $n i32) (if (local.get $n) (then (call_indirect (type $t) (i32.sub (local.get $n) (i32.const 1)) (i32.const 0))))) (func (export "go") (param i32) (call $walk (local.get 0))))' > %t.ind.wat
;; RUN: wasm-opt %t.ind.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=IND

;; A function reachable only through a table initializer is address-taken too.
;; RUN: echo '(module (type $ii (func (param i32) (result i32))) (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (table $t 1 1 funcref (ref.func $fib)) (func $fib (type $ii) (param $n i32) (result i32) (if (result i32) (i32.lt_s (local.get $n) (i32.const 2)) (then (local.get $n)) (else (call_indirect $t (type $ii) (i32.sub (local.get $n) (i32.const 1)) (i32.const 0))))))' > %t.tinit.wat
;; RUN: wasm-opt %t.tinit.wat --enable-reference-types --enable-gc --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=TINIT

;; Work between ticks is bounded, not only cycles: in a call DAG where each
;; function calls the one below twice, the first function whose bound on calls
;; exceeds 1024 ($f10, 2046 calls) is throttled at its entry, and $f9 (1022) is
;; not.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (global $c (mut i32) (i32.const 0)) (func $f0 (global.set $c (i32.add (global.get $c) (i32.const 1)))) (func $f1 (call $f0) (call $f0)) (func $f2 (call $f1) (call $f1)) (func $f3 (call $f2) (call $f2)) (func $f4 (call $f3) (call $f3)) (func $f5 (call $f4) (call $f4)) (func $f6 (call $f5) (call $f5)) (func $f7 (call $f6) (call $f6)) (func $f8 (call $f7) (call $f7)) (func $f9 (call $f8) (call $f8)) (func $f10 (call $f9) (call $f9)) (func $f11 (call $f10) (call $f10)) (func (export "run") (call $f11)))' > %t.dag.wat
;; RUN: wasm-opt %t.dag.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=DAG
;; RUN: wasm-opt %t.dag.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -o %t.dag.out

;; The return path: a function on a cycle also ticks after its last call, so a
;; returning recursion ticks once per frame; an early `return` branches to that
;; tick.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (export "fib" (func $fib)) (func $fib (param $n i32) (result i32) (if (result i32) (i32.lt_s (local.get $n) (i32.const 2)) (then (return (local.get $n))) (else (i32.add (call $fib (i32.sub (local.get $n) (i32.const 1))) (call $fib (i32.sub (local.get $n) (i32.const 2))))))))' > %t.ret.wat
;; RUN: wasm-opt %t.ret.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=RET
;; RUN: wasm-opt %t.ret.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -o %t.ret.out

;; The unwinding path: a catch body in a function on a cycle ticks first,
;; after its pop is saved, so a recursion unwound by catch-and-rethrow ticks
;; once per frame that handles the exception.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (tag $e (param i32)) (func $g) (func $f (export "f") (param $n i32) (if (i32.eqz (local.get $n)) (then (throw $e (i32.const 1)))) (try (do (call $f (i32.sub (local.get $n) (i32.const 1)))) (catch $e (drop (pop i32)) (call $g) (rethrow 0)))))' > %t.land.wat
;; RUN: wasm-opt %t.land.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=LAND
;; RUN: wasm-opt %t.land.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -o %t.land.out

;; The handler that does an unwinding recursion's work need not lie on a
;; cycle: every catch body whose try contains a call ticks first.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (func $g) (func $k (try (do (call $g)) (catch_all (call $g) (rethrow 0)))) (func (export "go") (call $k)))' > %t.landx.wat
;; RUN: wasm-opt %t.landx.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=LANDX
;; The output is translated to exnref before it is certified; a try_table
;; catch destination is a landing too, and the tick that leads it passes.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (import "env" "g" (func $g)) (memory 1) (func $k (try (do (call $g)) (catch_all (call $g) (rethrow 0)))) (func (export "go") (call $k)))' > %t.landxr.wat
;; RUN: wasm-opt %t.landxr.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 --emit-exnref -S -o - | filecheck %s --check-prefix=LANDXR

;; Asyncify cannot unwind from a catch body, so every tick in one polls the
;; host poll (no rewind site), a loop's in it included, and every call in a
;; catch body, a try body nested in one included, is followed by a trap if
;; Asyncify's state is no longer normal. A loop in a try body is ticked as
;; usual (the scan of a try body for calls reads the ticks already inserted).
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func $hp (result i32))) (import "env" "io" (func $io)) (memory 1) (func $g) (func $k (export "k") (param $n i32) (try (do (loop $l (call $g) (br_if $l (local.get $n)))) (catch_all (loop $m (br_if $m (local.get $n))) (try (do (call $io)) (catch_all)) (call $g)))))' > %t.cbody.wat
;; RUN: wasm-opt %t.cbody.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=CBODY
;; RUN: wasm-opt %t.cbody.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 --emit-exnref -o %t.cbody.out
;; The final module is certified for both: a pass that moves the rewindable
;; poll back into a catch body (here, inlining a function with a loop into
;; one) is refused, and so is -tnh, which would delete every trap.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (import "env" "mark" (func $mark (param i32))) (memory 1) (export "memory" (memory 0)) (tag $t) (func $thr (throw $t)) (func $burn (export "burn") (param $n i32) (loop $l (local.set $n (i32.sub (local.get $n) (i32.const 1))) (br_if $l (local.get $n)))) (func $g (param $n i32) (loop $l (local.set $n (i32.sub (local.get $n) (i32.const 1))) (br_if $l (local.get $n)))) (func $f (export "f") (try (do (call $thr)) (catch_all (call $g (i32.const 3)) (call $mark (i32.const 1))))))' > %t.inl.wat
;; RUN: not wasm-opt %t.inl.wat --enable-exception-handling --asyncify --pass-arg=asyncify-firebox-signal-polls --inline-functions-with-loops --flexible-inline-max-function-size=100000 --inlining -o %t.inl.out 2>&1 | filecheck %s --check-prefix=INLPOLL
;; RUN: not test -e %t.inl.out
;; RUN: wasm-opt %t.inl.wat --enable-exception-handling --asyncify --pass-arg=asyncify-firebox-signal-polls -O3 -o %t.inl3.out
;; RUN: not wasm-opt %t.inl.wat --enable-exception-handling --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -tnh -o %t.tnh.out 2>&1 | filecheck %s --check-prefix=TNH
;; RUN: not test -e %t.tnh.out

;; A non-nullable reference result has no zero for Asyncify to return or
;; stash while unwinding: refused, not an assertion.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (memory 1) (elem declare func $g) (func $g (export "g") (param $n i32) (result (ref func)) (if (local.get $n) (then (drop (call $g (i32.sub (local.get $n) (i32.const 1)))))) (ref.func $g)))' > %t.nondef.wat
;; RUN: not wasm-opt %t.nondef.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -o %t.nondef.out 2>&1 | filecheck %s --check-prefix=NONDEF
;; RUN: not test -e %t.nondef.out

;; The certificate assumes Asyncify's state starts at 0; a pass that changes
;; its initializer is refused.
;; RUN: not wasm-opt %t.rec.wat --asyncify --pass-arg=asyncify-firebox-signal-polls --set-globals --pass-arg=set-globals@__asyncify_state=1 -o %t.st.out 2>&1 | filecheck %s --check-prefix=STATE
;; RUN: not test -e %t.st.out

;; An exnref try_table is no longer a refusal: since #TZZ (039a6bba5), Flatten
;; has a try_table arm and Asyncify instruments it like a block, so the call
;; inside it may unwind. With polls the module is certified and written.
;; RUN: echo '(module (import "wasix_32v1" "__fbx_signal_poll" (func (result i32))) (import "env" "f" (func $f)) (memory 1) (func (export "run") (try_table (catch_all 0) (call $f))))' > %t.exn.wat
;; RUN: wasm-opt %t.exn.wat -all --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o %t.exn.out
;; RUN: filecheck %s --check-prefix=EXN < %t.exn.out
;; RUN: filecheck %s --check-prefix=EXNPOLL < %t.exn.out
;; RUN: wasm-opt %t.exn.wat -all --asyncify -S -o - | filecheck %s --check-prefix=EXN

;; A directory target is refused when it is opened, before anything is
;; published.
;; RUN: rm -rf %t.adir && mkdir %t.adir
;; RUN: not wasm-opt %t.rec.wat --asyncify --pass-arg=asyncify-firebox-signal-polls --symbolmap=%t.adir -o %t.adir.out 2>&1 | filecheck %s --check-prefix=ISDIR
;; RUN: not test -e %t.adir.out
;; RUN: not wasm-opt %t.rec.wat --asyncify --pass-arg=asyncify-firebox-signal-polls --symbolmap=%t.adir.sym -o %t.adir 2>&1 | filecheck %s --check-prefix=ISDIR
;; RUN: not test -e %t.adir.sym

;; With polls, --extra-fuzz-command (which writes the module before its polls
;; to the output path) is refused, and so is a run that would leave a source
;; map beside an uncertified output.
;; RUN: not wasm-opt %t.rec.wat --asyncify --pass-arg=asyncify-firebox-signal-polls --extra-fuzz-command=true -o %t.xf.out 2>&1 | filecheck %s --check-prefix=XFUZZ
;; RUN: not test -e %t.xf.out
;; RUN: not wasm-opt %t.dead.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -O2 -g --output-source-map=%t.dead.map -o %t.dead2.out 2>&1 | filecheck %s --check-prefix=DEAD
;; RUN: not test -e %t.dead.map
;; RUN: wasm-opt %t.rec.wat --asyncify --pass-arg=asyncify-firebox-signal-polls -g --output-source-map=%t.rec.map -o %t.rec.out
;; RUN: test -e %t.rec.map

;; The positive control: the WASIX import of the module's width and a loop.
;; RUN: echo '(module (import "wasix_64v1" "__fbx_signal_poll" (func (result i32))) (memory i64 1) (func (param i32) (loop $l (br_if $l (local.get 0)))))' > %t.ok64.wat
;; RUN: wasm-opt %t.ok64.wat --enable-memory64 --asyncify --pass-arg=asyncify-firebox-signal-polls -S -o - | filecheck %s --check-prefix=OK64

;; ENV: the module imports env.__fbx_signal_poll, not the WASIX host poll
;; NONE: the module does not import wasix_32v1/wasix_64v1.__fbx_signal_poll () -> i32
;; SIG: wasix_32v1.__fbx_signal_poll is not () -> i32
;; NOLOOP: the module has no loop and no function that may lie on a call cycle, so no rewindable poll can be inserted
;; OK64: (import "wasix_64v1" "__fbx_signal_poll_asyncify"
;; X32: the module imports wasix_32v1.__fbx_signal_poll, but its memory is i64, whose poll is wasix_64v1.__fbx_signal_poll
;; X64: the module imports wasix_64v1.__fbx_signal_poll, but its memory is i32, whose poll is wasix_32v1.__fbx_signal_poll
;; NOMEM: the module has 0 memories
;; TWOMEM: the module has 2 memories
;; DEAD: the output contains no rewindable poll; the passes after the insertion removed every polled loop
;; PREEXIST: the module already imports wasix_32v1.__fbx_signal_poll_asyncify, so the polls this pass inserts could not be told apart from it
;; TAIL: makes a tail call, which can iterate without a loop, so no loop poll bounds it
;; ASYIMP: the module imports asyncify.start_unwind, so it could change Asyncify's state
;; OK32: (import "wasix_32v1" "__fbx_signal_poll_asyncify"
;; EXPGLOB: asyncify-export-globals would export Asyncify's state
;; UNCERT: --pass-arg=asyncify-firebox-signal-polls: {{wasm-metadce|wasm2js}} does not certify the polls in the module it writes; insert them with wasm-opt
;; REC: (func $fib
;; REC: (global.set $__fbx_asyncify_poll_budget
;; REC: (call $__fbx_signal_poll_asyncify)
;; REC: (call $fib
;; TINIT: (func $fib
;; TINIT: (call $__fbx_signal_poll_asyncify)
;; TINIT: (call_indirect
;; XFUZZ: --extra-fuzz-command writes the module before its polls to the output path
;; DAG: (func $f9
;; DAG-NOT: __fbx_signal_poll_asyncify
;; DAG: (func $f10
;; DAG: (call $__fbx_signal_poll_asyncify)
;; DAG: (func $f11
;; RET: (func $fib
;; RET: (block $fbx_exit
;; RET: (call $__fbx_signal_poll_asyncify)
;; RET: (br $fbx_exit
;; RET: (call $__fbx_signal_poll_asyncify)
;; LAND: (catch $e
;; LAND-NEXT: (local.set
;; LAND-NEXT: (pop i32)
;; LAND-NOT: __fbx_signal_poll_asyncify
;; LAND: (call $fimport$0)
;; LAND: (unreachable)
;; LAND: (call $g)
;; LAND: (unreachable)
;; LAND: (rethrow
;; LANDX: (func $k
;; LANDX: (catch_all
;; LANDX-NOT: __fbx_signal_poll_asyncify
;; LANDX: (call $fimport$0)
;; LANDX: (unreachable)
;; LANDX: (call $g)
;; LANDX: (unreachable)
;; LANDX: (rethrow
;; LANDXR: (try_table (catch_all_ref
;; LANDXR: (call $g)
;; LANDXR-NOT: __fbx_signal_poll_asyncify
;; LANDXR: (call $fimport$0)
;; LANDXR: (unreachable)
;; LANDXR: (call $g)
;; LANDXR: (unreachable)
;; LANDXR: (throw_ref
;; INLPOLL: the output has 1 call(s) to the rewindable poll in a catch body or exception handler
;; TNH: --traps-never-happen would remove the trap after each call in a catch body
;; CBODY: (func $k
;; CBODY: (try
;; CBODY: (loop $l
;; CBODY: (call $__fbx_signal_poll_asyncify)
;; CBODY: (call $g)
;; CBODY: (catch_all
;; CBODY-NOT: __fbx_signal_poll_asyncify
;; CBODY: (call $hp)
;; CBODY: (unreachable)
;; CBODY: (loop $m
;; CBODY-NOT: __fbx_signal_poll_asyncify
;; CBODY: (call $hp)
;; CBODY: (unreachable)
;; CBODY: (call $io)
;; CBODY: (unreachable)
;; CBODY: (call $g)
;; CBODY: (unreachable)
;; NONDEF: Fatal: asyncify: a call returns a non-defaultable type ((ref func))
;; STATE: does not start Asyncify's state at 0
;; EXNPOLL: (import "wasix_32v1" "__fbx_signal_poll_asyncify"
;; EXN:      (try_table (catch_all $label)
;; EXN:       (call $f)
;; EXN-NEXT:  (if
;; EXN-NEXT:   (i32.eq
;; EXN-NEXT:    (global.get $__asyncify_state)
;; EXN-NEXT:    (i32.const 1)
;; EXN-NEXT:   )
;; EXN-NEXT:   (then
;; EXN-NEXT:    (br $__asyncify_unwind
;; ISDIR: Failed opening output file '{{.*}}adir': Is a directory
;; IND: (func $walk
;; IND: (call $__fbx_signal_poll_asyncify)
;; IND: (call_indirect

(module
  (import "wasix_32v1" "__fbx_signal_poll" (func $poll (result i32)))
  (memory 1)
  (func $f (result i32) (call $poll)))
