(module
  (memory (export "memory") 1)
  (func (export "_start")
    (local $i i32)
    (i32.store8 (i32.const 100) (i32.const 90))
    (loop $l
      (i32.store8 (i32.and (local.get $i) (i32.const 4095)) (local.get $i))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $l))))
