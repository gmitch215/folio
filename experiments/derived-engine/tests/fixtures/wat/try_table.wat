(module
  (func (export "tt")
    (block $b
      (try_table (catch_all $b)
        nop))))
