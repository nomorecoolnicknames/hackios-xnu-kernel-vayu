/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 *
 */
/* IPA 4.1 scalar-only rule diagnostics. Layout/lengths: SM8150 ipahal_fltrt{,_i.h}. */
#ifndef _SYS_VAYU_IPA_DL_RULES_H_
#define _SYS_VAYU_IPA_DL_RULES_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum vayu_dl_kind { VAYU_DL_ZERO, VAYU_DL_LOCAL, VAYU_DL_SMEM497, VAYU_DL_IMEM, VAYU_DL_OTHER, VAYU_DL_INVALID };
struct vayu_dl_pointer { enum vayu_dl_kind kind; uint32_t offset, available; uint8_t low_bits; bool skip; };
static inline struct vayu_dl_pointer
vayu_dl_pointer(uint64_t p, uint64_t zero, uint64_t base, uint32_t size)
{
 struct vayu_dl_pointer r={.kind=VAYU_DL_INVALID,.skip=true,.low_bits=(uint8_t)(p&127)};
 if(!p || p==zero){r.kind=VAYU_DL_ZERO;return r;}
 if(p&1){
  uint64_t off=((p&~1ULL)/128)*8;
  r.kind=VAYU_DL_LOCAL;
  if((p&127)!=1 || off<0x280 || off>0x23fc-8) return r;
  r.offset=(uint32_t)off;r.available=0x23fc-r.offset;r.skip=false;return r;
 }
 if(p>=0x146bd000 && p<0x146bf000){r.kind=VAYU_DL_IMEM;return r;}
 r.kind=VAYU_DL_OTHER;
 if(base && size>=8 && p>=base && p-base<=size-8){
  r.kind=VAYU_DL_SMEM497;
  if(p&127) return r;
  r.offset=(uint32_t)(p-base);r.available=size-r.offset;r.skip=false;
 }
 return r;
}
/* Downstream readback adds the table header base to the decoded local relative offset. */
static inline struct vayu_dl_pointer
vayu_dl_pointer_relbase(uint64_t p,uint64_t zero,uint64_t base,uint32_t size,uint32_t table,uint32_t restricted)
{
 if(!(p&1) || p==zero)return vayu_dl_pointer(p,zero,base,size);
 struct vayu_dl_pointer r={.kind=VAYU_DL_LOCAL,.skip=true,.low_bits=(uint8_t)(p&127)};
 uint64_t rel=((p&~1ULL)/128)*8,final=(uint64_t)restricted+table+rel,end=(uint64_t)restricted+0x23fc;
 if((p&127)!=1 || (restricted&7) || (table&7) || restricted>0x2800-0x23fc || final<(uint64_t)restricted+0x280 || final>end-8 || final>0x2800-8)return r;
 r.offset=(uint32_t)(final-restricted);r.available=(uint32_t)(end-final);r.skip=false;return r;
}
static inline uint64_t vayu_dl_le64(const uint8_t *p) { uint64_t v=0;for(unsigned i=0;i<8;i++)v|=(uint64_t)p[i]<<(8*i);return v; }
static inline unsigned vayu_dl_count(uint16_t v) { unsigned n=0;while(v){n+=v&1;v>>=1;}return n; }
static inline unsigned
vayu_dl_rule_length(uint16_t en)
{
 unsigned extra=vayu_dl_count(en&0x3dff),rest=32*vayu_dl_count(en&0x18)+8*vayu_dl_count(en&0x3e0)+4*vayu_dl_count(en&0x7c00);
 return 8+((extra+7)&~7u)+((rest+7)&~7u);
}
struct vayu_dl_rule {
 uint16_t length,en,priority,id,hdr_offset;
 uint8_t action,rt_index,dst;
 bool system,proc_ctx,retain;
};
struct vayu_dl_table { struct vayu_dl_rule rules[8]; uint16_t bytes; uint8_t count; bool terminated,truncated; };
static inline struct vayu_dl_table
vayu_dl_parse(const uint8_t *p, size_t n, bool filter)
{
 struct vayu_dl_table t={0};
 if(!p) {t.truncated=true;return t;}
 if(n>256)n=256;
 while(t.count<8){
  if(n-t.bytes<8){t.truncated=true;break;}
  uint64_t h=vayu_dl_le64(p+t.bytes);
  if(!h){t.terminated=true;t.bytes+=8;break;}
  unsigned len=vayu_dl_rule_length((uint16_t)h);
  if(len>n-t.bytes){t.truncated=true;break;}
  struct vayu_dl_rule *r=&t.rules[t.count++];
  r->length=len;r->en=(uint16_t)h;r->priority=(h>>32)&1023;r->id=(h>>48)&1023;
  if(filter){r->action=(h>>16)&31;r->rt_index=(h>>21)&31;r->retain=(h>>26)&1;}
  else {r->dst=(h>>16)&31;r->system=(h>>21)&1;r->hdr_offset=(h>>22)&511;r->proc_ctx=(h>>31)&1;r->retain=(h>>47)&1;}
  t.bytes+=len;
 }
 if(t.count==8 && !t.terminated)t.truncated=true;
 return t;
}
#endif
