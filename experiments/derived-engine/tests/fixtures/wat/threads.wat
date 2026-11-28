(module
  (memory (export "memory") 1 1 shared)
  (func (export "load") (result i32)
    i32.const 0
    i32.atomic.load)
  (func (export "add")
    i32.const 4
    i32.const 1
    i32.atomic.rmw.add
    drop))
