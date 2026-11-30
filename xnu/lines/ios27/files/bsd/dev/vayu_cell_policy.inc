/* All requests run on data_thread. DFS/DFC own and close separate diagnostic sockets. */
static LCK_GRP_DECLARE(policy_group,"vayu-cell-policy");
static LCK_MTX_DECLARE(policy_trace_lock,&policy_group);
static char policy_trace[131072];static size_t policy_trace_used;static uint32_t policy_trace_lost;
static struct {uint32_t node,port,generation,cleanup,handle;uint64_t deadline;} policy_context;
static struct {bool read,current,equal_valid,equal;uint32_t node,port,generation,cleanup;struct vayu_policy_settings value;} policy_profile;
static struct policy_client {
 struct qmi_handle qmi;uint32_t service,target,node,port;uint32_t sequence;bool found,conflict;bool live;
 uint8_t raw[1024];size_t raw_length;
} policy_clients[2];
static LCK_MTX_DECLARE(policy_client_lock,&policy_group);
static void
policy_log(const char *fmt,...) __printflike(1,2);
static void
policy_log(const char *fmt,...)
{
 char line[300];va_list args;va_start(args,fmt);int count=vsnprintf(line,sizeof(line),fmt,args);va_end(args);
 lck_mtx_lock(&policy_trace_lock);size_t n=strlen(line);
 if(count>=0 && (unsigned)count<sizeof(line) && n<sizeof(policy_trace)-policy_trace_used){memcpy(policy_trace+policy_trace_used,line,n+1);policy_trace_used+=n;}else policy_trace_lost++;
 lck_mtx_unlock(&policy_trace_lock);say("%s",line);
}
static int
policy_sysctl SYSCTL_HANDLER_ARGS
{
 int ret;lck_mtx_lock(&policy_trace_lock);ret=sysctl_handle_string(oidp,policy_trace,sizeof(policy_trace),req);lck_mtx_unlock(&policy_trace_lock);return ret;
}
SYSCTL_PROC(_kern,OID_AUTO,vayu_cell_policy_trace,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,0,0,policy_sysctl,"A","CELL19 private APN equality and read-oriented policy diagnostics");
static void
policy_begin(void)
{
 policy_context.node=data.wds_node;policy_context.port=data.wds_port;policy_context.generation=data.wds_generation;
 policy_context.cleanup=data.cleanup_seq;policy_context.handle=data.wds_handle;policy_context.deadline=now_ms()+22000;
}
static bool
policy_current(void)
{
 return policy_context.node==data.wds_node && policy_context.port==data.wds_port && session_current(policy_context.generation,policy_context.cleanup,policy_context.handle);
}
static uint32_t
policy_timeout(void)
{
 uint64_t now=now_ms();if(!policy_current() || now>=policy_context.deadline)return 0;
 uint64_t left=policy_context.deadline-now;return left<2000?(uint32_t)left:2000;
}
static int
policy_wds(uint16_t message,const struct qmi_elem_info *req_ei,const void *request,const struct qmi_elem_info *resp_ei,void *response,struct vayu_cell_result *result)
{
 if(message!=0x2b && message!=0x2d && message!=0x49 && message!=0x85 && message!=0x94)return -EINVAL;
 uint32_t timeout=policy_timeout();if(!timeout)return -ECANCELED;
 bool saved=data.raw_want;data.raw_want=false;
 int ret=data_request_ms("WDS private policy GET",policy_context.node,policy_context.port,message,req_ei,request,resp_ei,response,result,timeout);
 data.raw_want=saved;return ret;
}
static void
policy_result(const char *phase,const char *what,int ret,const struct vayu_cell_result *r)
{
 policy_log("cell-policy: %s %s t=%llu gen=%u ret=%d result=%u error=%u current=%u\n",phase,what,(unsigned long long)now_ms(),policy_context.generation,ret,r->result,r->error,policy_current());
}
static bool
policy_text_equal(const char *a,size_t an,const char *b,size_t bn)
{
 return vayu_policy_text_valid(a,an) && vayu_policy_text_valid(b,bn) && !strcmp(a,b);
}
static void
policy_read_profile(const char *phase)
{
 struct vayu_cell_wds_profile_req req={.profile={.type=0,.family=1}};
 memset(&policy_profile,0,sizeof(policy_profile));policy_profile.value.result=(struct vayu_cell_result){0xffff,0xffff};
 int ret=policy_wds(0x2b,vayu_cell_wds_profile_req_ei,&req,vayu_policy_profile_ei,&policy_profile.value,&policy_profile.value.result);
 struct vayu_policy_settings *v=&policy_profile.value;
 policy_profile.read=true;policy_profile.current=ret==0 && policy_current();policy_profile.node=policy_context.node;policy_profile.port=policy_context.port;
 policy_profile.generation=policy_context.generation;policy_profile.cleanup=policy_context.cleanup;
 policy_profile.equal_valid=policy_profile.current && v->apn_valid && data.apn[0] && vayu_policy_text_valid(v->apn,sizeof(v->apn));
 policy_profile.equal=policy_profile.equal_valid && policy_text_equal(v->apn,sizeof(v->apn),data.apn,sizeof(data.apn));
 policy_result(phase,"profile1",ret,&v->result);
 policy_log("cell-policy: profile1 exists=%u pdp_v=%u pdp=%u auth_v=%u auth=%u apn_equal_valid=%u apn_equal_exact=%u\n",policy_profile.current,policy_profile.current&&v->pdp_valid,v->pdp,policy_profile.current&&v->auth_valid,v->auth,policy_profile.equal_valid,policy_profile.equal);
}
static bool
policy_pre_start(void)
{
 if(cell_policy_diag!=1 && cell_profile_check!=1)return true;
 policy_begin();
 if(!policy_profile.read || policy_profile.generation!=policy_context.generation || policy_profile.cleanup!=policy_context.cleanup || policy_profile.node!=policy_context.node || policy_profile.port!=policy_context.port)policy_read_profile("before-start");
 if(data.start_profile==255 && !data.profile_index){
  struct vayu_cell_wds_default_profile_req q={.profile={.type=0,.family=0}};struct vayu_cell_wds_default_profile_resp r={.result={0xffff,0xffff}};
  int ret=policy_wds(0x49,vayu_cell_wds_default_profile_req_ei,&q,vayu_cell_wds_default_profile_resp_ei,&r,&r.result);
  if(!ret && policy_current() && r.index_valid)data.profile_index=r.index;
 }
 if(!policy_current())return false;
 if(cell_profile_check==1 && data.start_profile==1 && (!policy_profile.current || !policy_profile.equal_valid || !policy_profile.equal)){
  policy_log("cell-policy: profile1 check FAIL/UNKNOWN; no Start sent, private APN equality required\n");data.stage=DATA_FAILED;return false;
 }
 return true;
}
static struct policy_client *
policy_client_of(struct qmi_handle *q)
{
 for(unsigned i=0;i<2;i++)if(q==&policy_clients[i].qmi)return &policy_clients[i];return NULL;
}
static int
policy_new_server(struct qmi_handle *q,struct qmi_service *s)
{
 struct policy_client *c=policy_client_of(q);
 if(!c || s->service!=c->service || s->node!=c->target || s->version!=1 || !s->port)return -1;
 lck_mtx_lock(&policy_client_lock);
 if(c->found && (c->node!=s->node || c->port!=s->port)){c->conflict=true;c->sequence++;lck_mtx_unlock(&policy_client_lock);return -1;}
 c->node=s->node;c->port=s->port;c->sequence++;c->found=true;lck_mtx_unlock(&policy_client_lock);return 0;
}
static void
policy_del_server(struct qmi_handle *q,struct qmi_service *s)
{
 struct policy_client *c=policy_client_of(q);if(!c)return;
 lck_mtx_lock(&policy_client_lock);if(c->node==s->node && c->port==s->port){c->found=false;c->sequence++;}lck_mtx_unlock(&policy_client_lock);
}
static const struct qmi_ops policy_qmi_ops={.new_server=policy_new_server,.del_server=policy_del_server};
static bool
policy_discovered(struct policy_client *c)
{
 lck_mtx_lock(&policy_client_lock);bool done=c->found || c->conflict;lck_mtx_unlock(&policy_client_lock);return done;
}
static bool
policy_open(struct policy_client *c,unsigned service)
{
 memset(c,0,sizeof(*c));c->service=service;c->target=policy_context.node;
 int ret=qmi_handle_init(&c->qmi,4096,&policy_qmi_ops,NULL);if(ret<0){policy_log("cell-policy: svc=%#x client_init=%d UNKNOWN\n",service,ret);return false;}
 c->live=true;ret=qmi_add_lookup(&c->qmi,service,1,0);
 if(!ret)for(unsigned ms=0;ms<2000 && policy_timeout() && !policy_discovered(c);ms+=50)delay_for_interval(50,NSEC_PER_MSEC);
 lck_mtx_lock(&policy_client_lock);bool found=c->found,conflict=c->conflict,same=found&&c->node==c->target;lck_mtx_unlock(&policy_client_lock);
 bool ok=ret==0 && found && !conflict && same && policy_current();
 policy_log("cell-policy: svc=%#x discovery ret=%d same_node=%u found=%u conflict=%u usable=%u gen=%u\n",service,ret,same,found,conflict,ok,policy_context.generation);
 return ok;
}
static void
policy_close(struct policy_client *c)
{
 if(c->live){qmi_handle_release(&c->qmi);c->live=false;policy_log("cell-policy: svc=%#x own_client_closed=1\n",c->service);}
}
static int
policy_aux(struct policy_client *c,uint16_t message,const struct qmi_elem_info *req_ei,const void *request,const struct qmi_elem_info *resp_ei,void *response,struct vayu_cell_result *result)
{
 bool allowed=(c->service==0x30 && (message==0x21 || message==0x22 || message==0x2a)) || (c->service==0x4e && (message==0x20 || message==0x23));
 uint32_t timeout=policy_timeout();result->result=result->error=0xffff;
 lck_mtx_lock(&policy_client_lock);bool ready=c->found && !c->conflict && c->node==c->target;
 uint32_t sequence=c->sequence,node=c->node,port=c->port;lck_mtx_unlock(&policy_client_lock);
 if(!allowed || !c->live || !ready || !timeout)return -ECANCELED;
 struct sockaddr_qrtr to={.sq_family=AF_QIPCRTR,.sq_node=node,.sq_port=port};struct qmi_txn txn;
 int ret=qmi_txn_init(&c->qmi,&txn,resp_ei,response);if(ret<0)return ret;
 c->raw_length=0;txn.raw=c->raw;txn.raw_size=sizeof(c->raw);txn.raw_length=0;
 ret=qmi_send_request(&c->qmi,&to,&txn,message,128,req_ei,request);
 if(ret<0){qmi_txn_cancel(&txn);return ret;}
 ret=hakios_qmi_txn_wait_ms(&txn,timeout);c->raw_length=txn.raw_length;
 lck_mtx_lock(&policy_client_lock);bool current=c->found && !c->conflict && c->sequence==sequence && c->node==node && c->port==port;lck_mtx_unlock(&policy_client_lock);
 if(!policy_current() || !current)return -ECANCELED;
 if(ret<0)return ret;
 if(result->result!=0 || result->error!=0)return -EIO;
 return 0;
}
static void
policy_dfs(const char *phase)
{
 struct policy_client *c=&policy_clients[0];
 if(policy_open(c,0x30)){
  struct vayu_policy_dfs req={.family_valid=1,.family=4,.endpoint_valid=1,.endpoint={4,1},.mux_valid=1,.mux=1,.sub_valid=1,.sub=1};
  struct vayu_cell_result_resp bind={.result={0xffff,0xffff}};
  int ret=policy_aux(c,0x21,vayu_policy_dfs_bind_ei,&req,vayu_cell_result_resp_ei,&bind,&bind.result);policy_result(phase,"DFS-bind-new-client",ret,&bind.result);
  if(!ret){
   struct vayu_policy_dfs got={.result={0xffff,0xffff}};
   ret=policy_aux(c,0x22,NULL,NULL,vayu_policy_dfs_binding_ei,&got,&got.result);policy_result(phase,"DFS-GetBinding",ret,&got.result);
   bool match=ret==0 && got.family_valid && got.family==4 && got.endpoint_valid && got.endpoint.endpoint_type==4 && got.endpoint.interface_number==1 && got.mux_valid && got.mux==1 && got.sub_valid && got.sub==1;
   policy_log("cell-policy: DFS binding_match=%u family_v=%u endpoint_v=%u mux_v=%u sub_v=%u\n",match,got.family_valid,got.endpoint_valid,got.mux_valid,got.sub_valid);
   if(match){
    struct vayu_policy_mode mode={.result={0xffff,0xffff}};
    ret=policy_aux(c,0x2a,NULL,NULL,vayu_policy_mode_ei,&mode,&mode.result);policy_result(phase,"DFS-GetPowersave",ret,&mode.result);
    policy_log("cell-policy: DFS powersave_valid=%u mode=%u autoexit_valid=0 reason=no-GET-in-IDL\n",ret==0 && mode.valid && mode.mode<=1,ret==0 && mode.valid?mode.mode:0);
   }
  }
 }
 policy_close(c);
}
static void
policy_dfc(const char *phase)
{
 struct policy_client *c=&policy_clients[1];
 if(policy_open(c,0x4e)){
  struct vayu_session_wda_req req={.endpoint={4,1}};struct vayu_cell_result_resp bind={.result={0xffff,0xffff}};
  int ret=policy_aux(c,0x20,vayu_session_wda_req_ei,&req,vayu_cell_result_resp_ei,&bind,&bind.result);policy_result(phase,"DFC-bind-new-client",ret,&bind.result);
  if(!ret){
   static struct vayu_policy_flows got;memset(&got,0,sizeof(got));got.result=(struct vayu_cell_result){0xffff,0xffff};
   ret=policy_aux(c,0x23,NULL,NULL,vayu_policy_flows_ei,&got,&got.result);policy_result(phase,"DFC-GetFlowStatus",ret,&got.result);
   bool valid=ret==0 && c->raw_length<=sizeof(c->raw) && vayu_policy_flow_wire(c->raw,c->raw_length) && got.valid;
   policy_log("cell-policy: DFC flow_list_valid=%u count=%u (missing-bearer=UNKNOWN)\n",valid,valid?got.length:0);
   if(valid)for(unsigned i=0;i<got.length;i++){
    struct vayu_policy_flow *f=&got.flow[i];policy_log("cell-policy: DFC sub=%u mux=%u bearer=%u credit=%u seq=%u rx_bytes_valid=0 reason=not-in-GET-EI\n",f->sub,f->mux,f->bearer,f->bytes,f->sequence);
   }
  }
 }
 policy_close(c);
}
static void
policy_snapshot(const char *phase)
{
 if(cell_policy_diag!=1)return;
 policy_begin();policy_log("cell-policy: [cell176] phase=%s t=%llu gen=%u hgen=%u handle_valid=%u budget_ms=22000\n",phase,(unsigned long long)now_ms(),policy_context.generation,data.wds_handle_generation,policy_context.handle!=0);
 if(!policy_context.handle || !policy_current() || data.wds_sub!=1){policy_log("cell-policy: snapshot INVALID scope/session/subscription\n");return;}
 policy_read_profile(phase);
 struct vayu_cell_wds_settings_req req={.requested_settings=0x8d};struct vayu_policy_settings runtime={.result={0xffff,0xffff}};
 int ret=policy_wds(0x2d,vayu_cell_wds_settings_req_ei,&req,vayu_policy_settings_ei,&runtime,&runtime.result);policy_result(phase,"runtime-profile-mask0x8d",ret,&runtime.result);
 bool profile_apn=policy_profile.current&&policy_profile.value.apn_valid&&vayu_policy_text_valid(policy_profile.value.apn,sizeof(policy_profile.value.apn));
 bool ok=ret==0 && policy_current(),apn=ok && runtime.apn_valid && vayu_policy_text_valid(runtime.apn,sizeof(runtime.apn));
 policy_log("cell-policy: runtime profile_v=%u type=%u index=%u pdp_v=%u pdp=%u auth_v=%u auth=%u apn_boot_equal_v=%u apn_boot_equal=%u apn_profile1_equal_v=%u apn_profile1_equal=%u\n",
     ok&&runtime.profile_valid,runtime.profile.type,runtime.profile.index,ok&&runtime.pdp_valid,runtime.pdp,ok&&runtime.auth_valid,runtime.auth,apn&&data.apn[0]!=0,apn&&data.apn[0]&&policy_text_equal(runtime.apn,sizeof(runtime.apn),data.apn,sizeof(data.apn)),apn&&profile_apn,apn&&profile_apn&&policy_text_equal(runtime.apn,sizeof(runtime.apn),policy_profile.value.apn,sizeof(policy_profile.value.apn)));
 struct vayu_policy_attach attach={.result={0xffff,0xffff}};
 ret=policy_wds(0x85,NULL,NULL,vayu_policy_attach_ei,&attach,&attach.result);policy_result(phase,"LTE-attach-parameters",ret,&attach.result);
 ok=ret==0 && policy_current();apn=ok&&attach.apn_valid&&vayu_policy_text_valid(attach.apn,sizeof(attach.apn));
 policy_log("cell-policy: attach ip_v=%u ip_support=%u ota_v=%u ota=%u apn_boot_equal_v=%u apn_boot_equal=%u apn_profile1_equal_v=%u apn_profile1_equal=%u\n",ok&&attach.ip_valid,attach.ip,ok&&attach.ota_valid,attach.ota,apn&&data.apn[0]!=0,apn&&data.apn[0]&&policy_text_equal(attach.apn,sizeof(attach.apn),data.apn,sizeof(data.apn)),apn&&profile_apn,apn&&profile_apn&&policy_text_equal(attach.apn,sizeof(attach.apn),policy_profile.value.apn,sizeof(policy_profile.value.apn)));
 static struct vayu_policy_pdn list;memset(&list,0,sizeof(list));list.result=(struct vayu_cell_result){0xffff,0xffff};
 ret=policy_wds(0x94,NULL,NULL,vayu_policy_pdn_ei,&list,&list.result);policy_result(phase,"LTE-attach-profile-list",ret,&list.result);ok=ret==0&&policy_current();
 policy_log("cell-policy: attach_profiles current_v=%u current_count=%u pending_v=%u pending_count=%u NOT-live-PDN-count\n",ok&&list.current_valid,ok&&list.current_valid?list.current_len:0,ok&&list.pending_valid,ok&&list.pending_valid?list.pending_len:0);
 if(ok){for(unsigned i=0;list.current_valid && i<list.current_len;i++)policy_log("cell-policy: attach current[%u] profile_id=%u\n",i,list.current[i]);for(unsigned i=0;list.pending_valid && i<list.pending_len;i++)policy_log("cell-policy: attach pending[%u] profile_id=%u\n",i,list.pending[i]);}
 if(policy_timeout())policy_dfs(phase);if(policy_timeout())policy_dfc(phase);
 policy_log("cell-policy: phase=%s end_ms=%llu current=%u trace_lost=%u\n",phase,(unsigned long long)now_ms(),policy_current(),policy_trace_lost);
}
