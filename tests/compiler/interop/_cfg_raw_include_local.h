// Included by test_cfg_raw_include*.zc with `include "..."` under a @cfg that holds, and imported
// plainly by them after _cfg_raw_include_mod.zc imports it under one that does not.
#ifndef CFG_RAW_INCLUDE_LOCAL_H
#define CFG_RAW_INCLUDE_LOCAL_H
static inline int cfg_raw_local_value(void)
{
    return 5;
}
#endif
