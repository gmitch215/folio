(module
  (import "wasi_snapshot_preview1" "random_get" (func $rg (param i32 i32) (result i32)))
  (memory (export "memory") 1)
  (func (export "_start")
    (drop (call $rg (i32.const 0) (i32.const 4096)))
    (loop $spin (br $spin))))
