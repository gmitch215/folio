(module
  (import "env" "abort" (func (param i32 i32 i32 i32)))
  (memory (export "memory") 1)
  (func (export "run")
    i32.const 0 i32.const 0 i32.const 0 i32.const 0
    call 0))
