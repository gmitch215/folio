(module
  (memory (export "memory") 1)
  (func (export "_start")
    (local $i i32)
    (block $done
      (loop $l
        (br_if $done (i32.ge_u (local.get $i) (i32.const 1000000)))
        (i32.store8 (i32.and (local.get $i) (i32.const 65535))
          (i32.add (i32.mul (local.get $i) (i32.const 7)) (i32.const 3)))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $l)))))
