SECTIONS
{
  .runtime_input_rgb 0x81000000 : ALIGN(64)
  {
    KEEP(*(.runtime_input_rgb))
  }
  .model_blob 0x8C000000 : ALIGN(16)
  {
    KEEP(*(.model_blob))
  }
}
ASSERT(ADDR(.runtime_input_rgb) == 0x81000000,
       "runtime: RGB input segment must begin at CDC_RAW_IN0")
ASSERT(SIZEOF(.runtime_input_rgb) == 0x0012C000,
       "runtime: RGB input must be exactly 640x640x3 bytes")
ASSERT(SIZEOF(.runtime_input_rgb) <= 0x00800000,
       "runtime: RGB input exceeds the CDC_RAW_IN0 input window")
ASSERT(ADDR(.model_blob) == 0x8C000000,
       "runtime: model segment must begin at BLOB")
ASSERT(SIZEOF(.model_blob) > 0, "runtime: model BLOB segment is empty")
ASSERT(SIZEOF(.model_blob) <= 0x03000000, "runtime: model exceeds the 48 MiB BLOB")
