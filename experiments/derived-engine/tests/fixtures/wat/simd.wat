(module
  (memory 1)
  (func (export "splat") (result v128)
    i32.const 7
    i32x4.splat
    v128.const i32x4 1 2 3 4
    i32x4.add
    v128.const i8x16 15 14 13 12 11 10 9 8 7 6 5 4 3 2 1 0
    i8x16.shuffle 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15)
  (func (export "lane") (result i32)
    v128.const i32x4 1 2 3 4
    i32x4.extract_lane 2))
