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
/* SM8150 IPA4.1 status32. Only scalar whitelist fields leave the private stream buffer. */
#ifndef _SYS_VAYU_IPA_STATUS_H_
#define _SYS_VAYU_IPA_STATUS_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define VAYU_STATUS_FRAME_MAX (4u+65535u+8u)
struct vayu_ipa_status {
 uint16_t mask,length,filter_id,route_id,header_offset;
 uint8_t opcode,exception,src,dst,route_index;
 bool fields_valid,dst_valid,filter_miss,route_miss,ucp,header_local;
};
static inline uint64_t vayu_status_le64(const uint8_t *p){uint64_t v=0;for(unsigned i=0;i<8;i++)v|=(uint64_t)p[i]<<(8*i);return v;}
static inline struct vayu_ipa_status
vayu_status_decode(const uint8_t *p)
{
 struct vayu_ipa_status s={.opcode=p[0]};
 s.fields_valid=s.opcode==1 || s.opcode==4 || s.opcode==8 || s.opcode==0x40;
 if(!s.fields_valid)return s;
 uint64_t a=vayu_status_le64(p),b=vayu_status_le64(p+8),d=vayu_status_le64(p+24);
 s.exception=(a>>8)&255;s.mask=(a>>16)&65535;s.length=(a>>32)&65535;s.src=(a>>48)&31;s.dst=(a>>56)&31;s.dst_valid=s.exception==0;
 s.filter_id=(b>>36)&1023;s.route_id=(b>>54)&1023;s.route_index=(b>>49)&31;s.ucp=(b>>48)&1;
 s.filter_miss=s.filter_id==1023;s.route_miss=s.route_id==1023;s.header_local=(d>>32)&1;s.header_offset=(d>>33)&1023;
 return s;
}
enum vayu_status_kind {VAYU_STATUS_RECORD=1,VAYU_STATUS_FRAME,VAYU_STATUS_ERROR};
struct vayu_status_event {
 enum vayu_status_kind kind;struct vayu_ipa_status status;const uint8_t *frame;uint32_t length;
 uint64_t offset;uint8_t reason;bool source_only,close;
};
struct vayu_status_stream {
 uint8_t raw[32],frame[VAYU_STATUS_FRAME_MAX];
 uint32_t have,want;uint8_t stage;bool poisoned;uint64_t bytes,record_offset;
 struct vayu_ipa_status status;
};
/* A packet addressed to another consumer is only a source notification here.
 * Exception destination bits are invalid; retain that distinction in the record. */
static inline bool
vayu_status_payload(const struct vayu_ipa_status *s)
{
 if(!s->fields_valid || s->opcode==8 || !s->length)return false;
 if(s->dst_valid)return s->dst==11;
 return true; /* On this consumer, an exception cannot be routed using invalid destination bits. */
}
static inline bool
vayu_status_next(struct vayu_status_stream *s,const uint8_t **p,size_t *n,struct vayu_status_event *out)
{
 *out=(struct vayu_status_event){0};
 if(s->poisoned){*p+=*n;s->bytes+=*n;*n=0;return false;}
 for(;;){
  unsigned need=s->stage==0?32:s->stage==1?4:s->want;
  if(s->have<need){
   if(!*n)return false;
   if(!s->have && !s->stage)s->record_offset=s->bytes;
   size_t take=need-s->have;if(take>*n)take=*n;
   uint8_t *to=s->stage==0?s->raw:s->frame;
   for(size_t i=0;i<take;i++)to[s->have+i]=(*p)[i];
   *p+=take;*n-=take;s->have+=(uint32_t)take;s->bytes+=take;
   if(s->have<need)return false;
  }
  if(!s->stage){
   s->status=vayu_status_decode(s->raw);out->status=s->status;out->offset=s->record_offset;
   if(!s->status.fields_valid && s->status.opcode!=2 && s->status.opcode!=0x10 && s->status.opcode!=0x20){
    s->poisoned=true;out->kind=VAYU_STATUS_ERROR;out->reason=3;*p+=*n;s->bytes+=*n;*n=0;return true;
   }
   out->kind=VAYU_STATUS_RECORD;
   out->close=s->status.fields_valid && !s->status.length;
   out->source_only=s->status.fields_valid && s->status.opcode!=8 && s->status.length && !vayu_status_payload(&s->status);
   s->stage=vayu_status_payload(&s->status)?1:0;s->have=0;return true;
  }
  if(s->stage==1){
   unsigned len=(unsigned)s->frame[2]<<8|s->frame[3],pad=s->frame[0]&63;
   if(pad>len){
    s->poisoned=true;out->kind=VAYU_STATUS_ERROR;out->status=s->status;out->reason=1;out->offset=s->record_offset;
    *p+=*n;s->bytes+=*n;*n=0;return true;
   }
   s->want=4+len+((s->status.mask&0x100)?8:0);s->stage=2;continue;
  }
  out->kind=VAYU_STATUS_FRAME;out->status=s->status;out->frame=s->frame;out->length=s->want-((s->status.mask&0x100)?8:0);out->offset=s->record_offset;
  s->stage=0;s->have=0;return true;
 }
}
#endif
