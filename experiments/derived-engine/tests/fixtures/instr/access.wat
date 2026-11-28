(module
  (memory (export "mem") 16)
  (func $plain (result i32)
    i32.const 61440
    i32.load8_u)
  (func $work (param $sel i32) (param $v i64) (result i32)
    (local $f f32) (local $d f64) (local $t i32)
    local.get $v
    f64.convert_i64_u
    local.set $d
    local.get $v
    f32.convert_i64_u
    local.set $f
    (block $a
      (block $b
        (block $c
          (br_table $c $b $a (local.get $sel)))
        (i32.store8 (i32.const 53248) (i32.const 1)))
      (f64.store (i32.const 49152) (local.get $d)))
    (f32.store (i32.const 45056) (local.get $f))
    (local.set $t (i32.wrap_i64 (i64.load32_u (i32.const 57344))))
    (i32.add (local.get $t) (local.get $sel)))
  (func (export "run") (local $i i32)
    (local.set $i (i32.const 100))
    (block $done
      (loop $l
        (br_if $done (i32.eqz (local.get $i)))
        (drop (i32.load (i32.const 4096)))
        (local.set $i (i32.sub (local.get $i) (i32.const 1)))
        (br $l)))
    (local.set $i (i32.const 50))
    (block $done2
      (loop $l2
        (br_if $done2 (i32.eqz (local.get $i)))
        (i64.store offset=192 (i32.const 8000) (i64.const 7))
        (local.set $i (i32.sub (local.get $i) (i32.const 1)))
        (br $l2)))
    (memory.fill (i32.const 12288) (i32.const 170) (i32.const 12288))
    (memory.copy (i32.const 28672) (i32.const 24576) (i32.const 4096))
    (v128.store (i32.const 40960) (v128.load (i32.const 32768)))
    (drop (i32.atomic.load (i32.const 36864)))
    (drop (call $plain))
    (drop (call $work (i32.const 1) (i64.const 9)))
    unreachable))
