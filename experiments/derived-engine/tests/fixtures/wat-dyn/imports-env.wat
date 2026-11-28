(module
  (import "env" "host" (func $h))
  (memory (export "memory") 1)
  (func (export "_start") (call $h)))
