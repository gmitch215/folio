(module
  (import "env" "mem" (memory 4))
  (func (export "go") (param i32) (result i32)
    (i32.store (local.get 0) (i32.const 1))
    (i32.load (local.get 0))))
