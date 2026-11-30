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
/* Wire: libqmi WDS, QTI DFS v01 EI, SM8150 dfc_qmi.c. No credentials or addresses. */
#ifndef _SYS_VAYU_CELL_POLICY_QMI_H_
#define _SYS_VAYU_CELL_POLICY_QMI_H_
#include <sys/vayu_cell_session_qmi.h>
#define VAYU_POLICY_APN 151
#define VAYU_POLICY_ATTACH 56
#define VAYU_POLICY_FLOWS 16
#define POL_LEN(st,f,t) { .data_type=QMI_DATA_LEN,.elem_len=1,.elem_size=1,.array_type=NO_ARRAY,.tlv_type=(t),.offset=offsetof(st,f) }
#define POL_ARRAY(dt,st,f,t,n,ei) { .data_type=(dt),.elem_len=(n),.elem_size=sizeof(((st *)0)->f[0]),.array_type=VAR_LEN_ARRAY,.tlv_type=(t),.offset=offsetof(st,f),.ei_array=(ei) }
#define POL_TEXT(st,f,t) { .data_type=QMI_STRING,.elem_len=VAYU_POLICY_APN,.elem_size=1,.array_type=NO_ARRAY,.tlv_type=(t),.offset=offsetof(st,f) }
struct vayu_policy_profile_id { uint8_t type,index; };
static const struct qmi_elem_info vayu_policy_profile_id_ei[]={
 VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_profile_id,type,QMI_COMMON_TLV_TYPE),
 VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_profile_id,index,QMI_COMMON_TLV_TYPE),{.data_type=QMI_EOTI}
};
struct vayu_policy_settings {
 struct vayu_cell_result result;
 uint8_t pdp_valid,pdp,apn_valid,auth_valid,auth,profile_valid;
 char apn[VAYU_POLICY_APN];struct vayu_policy_profile_id profile;
};
#define POL_PROFILE_FIELDS \
 VAYU_EI_OPT(struct vayu_policy_settings,pdp_valid,0x11),VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_settings,pdp,0x11), \
 VAYU_EI_OPT(struct vayu_policy_settings,apn_valid,0x14),POL_TEXT(struct vayu_policy_settings,apn,0x14), \
 VAYU_EI_OPT(struct vayu_policy_settings,auth_valid,0x1d),VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_settings,auth,0x1d)
static const struct qmi_elem_info vayu_policy_profile_ei[]={VAYU_EI_RESULT(struct vayu_policy_settings),POL_PROFILE_FIELDS,{.data_type=QMI_EOTI}};
static const struct qmi_elem_info vayu_policy_settings_ei[]={VAYU_EI_RESULT(struct vayu_policy_settings),POL_PROFILE_FIELDS,
 VAYU_EI_OPT(struct vayu_policy_settings,profile_valid,0x1f),VAYU_EI_STRUCT(struct vayu_policy_settings,profile,0x1f,vayu_policy_profile_id_ei),{.data_type=QMI_EOTI}};
struct vayu_policy_attach {struct vayu_cell_result result;uint8_t apn_valid,ip_valid,ip,ota_valid,ota;char apn[VAYU_POLICY_APN];};
static const struct qmi_elem_info vayu_policy_attach_ei[]={VAYU_EI_RESULT(struct vayu_policy_attach),
 VAYU_EI_OPT(struct vayu_policy_attach,apn_valid,0x10),POL_TEXT(struct vayu_policy_attach,apn,0x10),
 VAYU_EI_OPT(struct vayu_policy_attach,ip_valid,0x11),VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_attach,ip,0x11),
 VAYU_EI_OPT(struct vayu_policy_attach,ota_valid,0x12),VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_attach,ota,0x12),{.data_type=QMI_EOTI}};
struct vayu_policy_pdn {struct vayu_cell_result result;uint8_t current_valid,pending_valid;uint32_t current_len,pending_len;uint16_t current[VAYU_POLICY_ATTACH],pending[VAYU_POLICY_ATTACH];};
static const struct qmi_elem_info vayu_policy_pdn_ei[]={VAYU_EI_RESULT(struct vayu_policy_pdn),
 VAYU_EI_OPT(struct vayu_policy_pdn,current_valid,0x10),POL_LEN(struct vayu_policy_pdn,current_len,0x10),POL_ARRAY(QMI_UNSIGNED_2_BYTE,struct vayu_policy_pdn,current,0x10,VAYU_POLICY_ATTACH,NULL),
 VAYU_EI_OPT(struct vayu_policy_pdn,pending_valid,0x11),POL_LEN(struct vayu_policy_pdn,pending_len,0x11),POL_ARRAY(QMI_UNSIGNED_2_BYTE,struct vayu_policy_pdn,pending,0x11,VAYU_POLICY_ATTACH,NULL),{.data_type=QMI_EOTI}};
struct vayu_policy_dfs {struct vayu_cell_result result;uint8_t family_valid,family,endpoint_valid,mux_valid,mux,sub_valid;struct vayu_cell_endpoint_info endpoint;uint32_t sub;};
#define POL_DFS_FIELDS \
 VAYU_EI_OPT(struct vayu_policy_dfs,family_valid,0x11),VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_dfs,family,0x11), \
 VAYU_EI_OPT(struct vayu_policy_dfs,endpoint_valid,0x12),VAYU_EI_STRUCT(struct vayu_policy_dfs,endpoint,0x12,vayu_cell_endpoint_info_ei), \
 VAYU_EI_OPT(struct vayu_policy_dfs,mux_valid,0x13),VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_dfs,mux,0x13), \
 VAYU_EI_OPT(struct vayu_policy_dfs,sub_valid,0x14),VAYU_EI(QMI_UNSIGNED_4_BYTE,struct vayu_policy_dfs,sub,0x14)
static const struct qmi_elem_info vayu_policy_dfs_bind_ei[]={POL_DFS_FIELDS,{.data_type=QMI_EOTI}};
static const struct qmi_elem_info vayu_policy_dfs_binding_ei[]={VAYU_EI_RESULT(struct vayu_policy_dfs),POL_DFS_FIELDS,{.data_type=QMI_EOTI}};
struct vayu_policy_mode {struct vayu_cell_result result;uint8_t valid,mode;};
static const struct qmi_elem_info vayu_policy_mode_ei[]={VAYU_EI_RESULT(struct vayu_policy_mode),VAYU_EI_OPT(struct vayu_policy_mode,valid,0x10),VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_mode,mode,0x10),{.data_type=QMI_EOTI}};
struct vayu_policy_qos {uint32_t id;int32_t ip;};
struct vayu_policy_flow {uint8_t sub,mux,bearer;uint32_t bytes;uint16_t sequence;uint32_t qos_len;struct vayu_policy_qos qos[2];};
static const struct qmi_elem_info vayu_policy_qos_ei[]={VAYU_EI(QMI_UNSIGNED_4_BYTE,struct vayu_policy_qos,id,0),VAYU_EI(QMI_SIGNED_4_BYTE_ENUM,struct vayu_policy_qos,ip,0),{.data_type=QMI_EOTI}};
static const struct qmi_elem_info vayu_policy_flow_ei[]={
 VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_flow,sub,0),VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_flow,mux,0),VAYU_EI(QMI_UNSIGNED_1_BYTE,struct vayu_policy_flow,bearer,0),
 VAYU_EI(QMI_UNSIGNED_4_BYTE,struct vayu_policy_flow,bytes,0),VAYU_EI(QMI_UNSIGNED_2_BYTE,struct vayu_policy_flow,sequence,0),
 POL_LEN(struct vayu_policy_flow,qos_len,0),POL_ARRAY(QMI_STRUCT,struct vayu_policy_flow,qos,0x10,2,vayu_policy_qos_ei),{.data_type=QMI_EOTI}};
struct vayu_policy_flows {struct vayu_cell_result result;uint8_t valid;uint32_t length;struct vayu_policy_flow flow[VAYU_POLICY_FLOWS];};
static const struct qmi_elem_info vayu_policy_flows_ei[]={VAYU_EI_RESULT(struct vayu_policy_flows),VAYU_EI_OPT(struct vayu_policy_flows,valid,0x10),POL_LEN(struct vayu_policy_flows,length,0x10),POL_ARRAY(QMI_STRUCT,struct vayu_policy_flows,flow,0x10,VAYU_POLICY_FLOWS,vayu_policy_flow_ei),{.data_type=QMI_EOTI}};
/* GET_FLOW_STATUS EI ends after qos_ids: rx_bytes in the host struct is not a GET wire field. */
static inline bool
vayu_policy_flow_wire(const uint8_t *p,size_t n)
{
 if(n<7 || p[0]!=QMI_RESPONSE || vayu_session_le16(p+3)!=0x23 || vayu_session_le16(p+5)!=n-7)return false;
 bool seen=false;p+=7;n-=7;
 while(n){
  if(n<3)return false;unsigned type=p[0],len=vayu_session_le16(p+1);p+=3;n-=3;if(len>n)return false;
  if(type==0x10){
   if(seen || !len)return false;seen=true;unsigned count=p[0];if(count>VAYU_POLICY_FLOWS)return false;
   const uint8_t *v=p+1;size_t left=len-1;
   for(unsigned i=0;i<count;i++){if(left<10 || v[9]>2)return false;unsigned size=10+8*v[9];if(size>left)return false;v+=size;left-=size;}
   if(left)return false;
  }
  p+=len;n-=len;
 }
 return true;
}
/* Exact private C-string equality; reject embedded NUL followed by hidden wire bytes. */
static inline bool
vayu_policy_text_valid(const char *p,size_t n)
{
 bool ended=false;for(size_t i=0;i<n;i++){if(!p[i])ended=true;else if(ended)return false;}return ended;
}
#endif
