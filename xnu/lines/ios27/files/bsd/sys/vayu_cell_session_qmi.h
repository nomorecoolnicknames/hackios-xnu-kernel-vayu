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
/* Whitelisted WDS diagnostics. Wire: libqmi 1.30.2 WDS/WDA IDL, optional bearer ID from 1.36. */
#ifndef _SYS_VAYU_CELL_SESSION_QMI_H_
#define _SYS_VAYU_CELL_SESSION_QMI_H_
#include <sys/vayu_cell_data_qmi.h>
struct vayu_session_events_req { uint8_t bearer, dormancy, current, call, flow; };
static const struct qmi_elem_info vayu_session_events_req_ei[] = {
 VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_session_events_req,bearer,0x12),
 VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_session_events_req,dormancy,0x13),
 VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_session_events_req,current,0x15),
 VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_session_events_req,call,0x17),
 VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_session_events_req,flow,0x1b),
 { .data_type=QMI_EOTI }
};
struct vayu_session_bearer { uint8_t network; uint32_t rat, so; };
static const struct qmi_elem_info vayu_session_bearer_ei[] = {
 VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_session_bearer,network,QMI_COMMON_TLV_TYPE),
 VAYU_EI(QMI_UNSIGNED_4_BYTE,struct vayu_session_bearer,rat,QMI_COMMON_TLV_TYPE),
 VAYU_EI(QMI_UNSIGNED_4_BYTE,struct vayu_session_bearer,so,QMI_COMMON_TLV_TYPE),
 { .data_type=QMI_EOTI }
};
struct vayu_session_resp { struct vayu_cell_result result; uint8_t valid, value; struct vayu_session_bearer bearer; uint8_t umts_valid, umts[33], gprs_valid, gprs[20]; };
static const struct qmi_elem_info vayu_session_byte_resp_ei[] = {
 VAYU_EI_RESULT(struct vayu_session_resp),
 VAYU_EI_OPT(struct vayu_session_resp,valid,0x01),
 VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_session_resp,value,0x01), { .data_type=QMI_EOTI }
};
static const struct qmi_elem_info vayu_session_bearer_resp_ei[] = {
 VAYU_EI_RESULT(struct vayu_session_resp),
 VAYU_EI_OPT(struct vayu_session_resp,valid,0x01),
 VAYU_EI_STRUCT(struct vayu_session_resp,bearer,0x01,vayu_session_bearer_ei), { .data_type=QMI_EOTI }
};
static const struct qmi_elem_info vayu_session_qos_resp_ei[] = {
 VAYU_EI_RESULT(struct vayu_session_resp),
 VAYU_EI_OPT(struct vayu_session_resp,umts_valid,0x17),
 { .data_type=QMI_UNSIGNED_1_BYTE,.elem_len=33,.elem_size=1,.array_type=STATIC_ARRAY,.tlv_type=0x17,.offset=offsetof(struct vayu_session_resp,umts) },
 VAYU_EI_OPT(struct vayu_session_resp,gprs_valid,0x19),
 { .data_type=QMI_UNSIGNED_1_BYTE,.elem_len=20,.elem_size=1,.array_type=STATIC_ARRAY,.tlv_type=0x19,.offset=offsetof(struct vayu_session_resp,gprs) },
 { .data_type=QMI_EOTI }
};
struct vayu_session_wda_req { struct vayu_cell_endpoint_info endpoint; };
static const struct qmi_elem_info vayu_session_wda_req_ei[] = {
 VAYU_EI_STRUCT(struct vayu_session_wda_req,endpoint,0x10,vayu_cell_endpoint_info_ei), { .data_type=QMI_EOTI }
};
/* A raw indication is reduced to these scalars before leaving the receive callback. */
struct vayu_session_ind { uint32_t valid, rat, so; uint16_t end, reason_type, reason; uint8_t status,reconfig,family,bearer_id,legacy,dormancy,network,call,flow,data_call_type,tethered_type; };
static inline uint16_t vayu_session_le16(const uint8_t *p) { return p[0]|(uint16_t)p[1]<<8; }
static inline uint32_t vayu_session_le32(const uint8_t *p) { return vayu_session_le16(p)|(uint32_t)vayu_session_le16(p+2)<<16; }
/* Valid bits: status, reason, verbose, family, bearer-id, legacy, dormancy, current, call, UL flow. */
static inline bool
vayu_session_decode_ex(const uint8_t *p, size_t n, uint16_t *message, struct vayu_session_ind *out, bool call_type)
{
 struct vayu_session_ind v={0}; uint32_t seen=0;
 if (n<7 || p[0]!=QMI_INDICATION || vayu_session_le16(p+5)!=n-7) return false;
 uint16_t id=vayu_session_le16(p+3); if (id!=0x22 && id!=1) return false;
 p+=7; n-=7;
 while (n) {
  if(n<3) return false;
  unsigned t=p[0],len=vayu_session_le16(p+1),bit=32,want=0; p+=3;n-=3;
  if(len>n) return false;
  if(id==0x22) {
   switch(t) { case 1:bit=0;want=2;break;case 0x10:bit=1;want=2;break;case 0x11:bit=2;want=4;break;case 0x12:bit=3;want=1;break;case 0x14:bit=4;want=1;break; }
  } else {
   switch(t) { case 0x17:bit=5;want=1;break;case 0x18:bit=6;want=1;break;case 0x1d:bit=7;want=9;break;case 0x1f:bit=8;want=1;break;case 0x27:bit=9;want=1;break;case 0x22:if(call_type){bit=10;want=2;}break; }
  }
  if(bit<32) {
   if(len!=want || (seen&(1u<<bit))) return false;
   seen|=1u<<bit;
   switch(bit) { case 0:v.status=p[0];v.reconfig=p[1];break;case 1:v.end=vayu_session_le16(p);break;
    case 2:v.reason_type=vayu_session_le16(p);v.reason=vayu_session_le16(p+2);break;
    case 3:v.family=p[0];break;case 4:v.bearer_id=p[0];break;case 5:v.legacy=p[0];break;
    case 6:v.dormancy=p[0];break;case 7:v.network=p[0];v.rat=vayu_session_le32(p+1);v.so=vayu_session_le32(p+5);break;
    case 8:v.call=p[0];break;case 9:v.flow=p[0];break;case 10:v.data_call_type=p[0];v.tethered_type=p[1];break; }
  }
  p+=len;n-=len;
 }
 if(id==0x22 && !(seen&1)) return false;
 v.valid=seen;*out=v;*message=id;return true;
}
static inline bool
vayu_session_decode(const uint8_t *p,size_t n,uint16_t *message,struct vayu_session_ind *out)
{ return vayu_session_decode_ex(p,n,message,out,false); }
#endif
