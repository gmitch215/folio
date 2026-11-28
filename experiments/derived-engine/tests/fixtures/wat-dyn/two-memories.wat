(module
  (memory $m0 1)
  (memory $m1 2)
  (func (export "_start")
    (i32.store $m0 (i32.const 16) (i32.const 0x11223344))
    (i64.store $m1 (i32.const 8) (i64.const 0x5566778899))
    unreachable))
