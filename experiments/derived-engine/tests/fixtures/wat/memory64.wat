(module
  (memory (export "memory") i64 1)
  (data (i64.const 8) "ab")
  (func (export "load") (result i32)
    i64.const 8
    i32.load8_u offset=0))
