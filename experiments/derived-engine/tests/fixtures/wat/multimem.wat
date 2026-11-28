(module
  (memory $m0 1)
  (memory $m1 2)
  (func (export "sizes") (result i32)
    memory.size $m1
    memory.size $m0
    i32.add)
  (func (export "copy")
    i32.const 0
    i32.const 0
    i32.const 4
    memory.copy $m0 $m1))
