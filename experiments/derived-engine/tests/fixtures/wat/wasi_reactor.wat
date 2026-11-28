(module
  (import "wasi_snapshot_preview1" "fd_write"
    (func $w (param i32 i32 i32 i32) (result i32)))
  (memory (export "memory") 1)
  (func (export "_initialize")
    i32.const 0 i32.const 0 i32.const 0 i32.const 0
    call $w
    drop))
