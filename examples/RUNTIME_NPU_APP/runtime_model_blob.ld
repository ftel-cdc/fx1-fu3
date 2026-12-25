SECTIONS
{
  .model_blob 0x8C000000 : ALIGN(16)
  {
    KEEP(*(.model_blob))
  }
}
ASSERT(ADDR(.model_blob) == 0x8C000000,
       "runtime: model segment must begin at BLOB")
ASSERT(SIZEOF(.model_blob) > 0, "runtime: model BLOB segment is empty")
ASSERT(SIZEOF(.model_blob) <= 0x03000000, "runtime: model exceeds the 48 MiB BLOB")
