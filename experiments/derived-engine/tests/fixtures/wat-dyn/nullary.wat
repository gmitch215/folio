(module
  (memory (export "memory") 1)
  (func (export "tiny_init")
    (i32.store8 (i32.const 0) (i32.const 7))))
