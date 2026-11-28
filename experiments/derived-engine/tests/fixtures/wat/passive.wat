(module
  (import "env" "g" (global $g i32))
  (memory (export "memory") 1)
  (data "abc")
  (data (i32.const 16) "xyz")
  (data (global.get $g) "hi")
  (data (i32.add (i32.const 4) (i32.mul (i32.const 2) (i32.const 8))) "ab"))
