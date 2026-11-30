/* RX callbacks only enqueue scalar records; printing runs on the IPA deferred thread. */
static struct vayu_status_stream status_stream;
static uint32_t status_read,status_write,status_seen,status_lost,status_phases,status_trace_lost;
static uint64_t status_records,status_frames,status_source,status_close,status_errors,status_completions;
static uint32_t status_completion_length;
static struct status_record {
 unsigned kind,phase,completion,length,reg,expected,have,want,stage;
 uint64_t ms,stream_offset,records,frames,source,close,errors;
 struct vayu_ipa_status status;
 bool source_only,aggr_close,ref,src_match,dst_match,ip_ok,ip_checksum,icmp_checksum,probe_echo,quoted_probe,poisoned;
 uint8_t ip_version,protocol,icmp_type,icmp_code;
} status_queue[128];
static char status_trace[131072];
static size_t status_trace_used;
static LCK_GRP_DECLARE(status_group,"vayu-ipa-status");
static LCK_MTX_DECLARE(status_trace_lock,&status_group);
static void
status_prefix(void)
{
 char line[128];int n=snprintf(line,sizeof(line),"ipa-status: [cell175] ep11=%u ep2_modem=%u lost=%u trace_lost=%u",ep11_status,ep2_status_modem,status_lost,status_trace_lost);
 memset(status_trace,' ',127);memcpy(status_trace,line,(size_t)n);status_trace[127]='\n';
 if(status_trace_used<128){status_trace_used=128;status_trace[128]=0;}
}
static void
status_log(const char *fmt,...) __printflike(1,2);
static void
status_log(const char *fmt,...)
{
 char line[280];va_list args;va_start(args,fmt);int count=vsnprintf(line,sizeof(line),fmt,args);va_end(args);
 lck_mtx_lock(&status_trace_lock);status_prefix();size_t n=strlen(line);
 if(count>=0 && (unsigned)count<sizeof(line) && n<sizeof(status_trace)-status_trace_used){memcpy(status_trace+status_trace_used,line,n+1);status_trace_used+=n;}
 else status_trace_lost++;
 status_prefix();lck_mtx_unlock(&status_trace_lock);say("%s",line);
}
static int
status_sysctl SYSCTL_HANDLER_ARGS
{
 int ret;lck_mtx_lock(&status_trace_lock);status_prefix();ret=sysctl_handle_string(oidp,status_trace,sizeof(status_trace),req);lck_mtx_unlock(&status_trace_lock);return ret;
}
SYSCTL_PROC(_kern,OID_AUTO,vayu_ipa_status_trace,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,0,0,status_sysctl,"A","CELL17 bounded status metadata");
static struct status_record *
status_push(unsigned kind)
{
 if(++status_seen>128 || status_write-status_read>=128){status_lost++;return NULL;}
 struct status_record *r=&status_queue[status_write++%128];memset(r,0,sizeof(*r));r->kind=kind;r->ms=flt_diag_now_ms();r->completion=(unsigned)status_completions;r->length=status_completion_length;return r;
}
static void
status_capture(unsigned phase)
{
 if((ep11_status!=1 && ep2_status_modem!=1) || (phase!=0 && phase!=1 && phase!=3))return;
 lck_mtx_lock(&ipa_data_lock);
 if(!prepared || stopping || !ipa_regs || (status_phases&(1u<<phase))){lck_mtx_unlock(&ipa_data_lock);return;}
 status_phases|=1u<<phase;
 struct status_record *r=status_push(1);
 if(r){r->phase=phase;r->expected=ep2_status_modem==1?0x1b:1;r->reg=*(volatile uint32_t *)(ipa_regs+ENDP_STATUS(ep2_status_modem==1?2:11));
  r->have=status_stream.have;r->want=status_stream.want;r->stage=status_stream.stage;r->poisoned=status_stream.poisoned;
  r->records=status_records;r->frames=status_frames;r->source=status_source;r->close=status_close;r->errors=status_errors;
 }
 lck_mtx_unlock(&ipa_data_lock);
}
static void
status_bad_event_locked(void)
{
 if(ep11_status!=1)return;
 status_stream.poisoned=true;status_errors++;struct status_record *r=status_push(3);if(r)r->phase=2;
}
static void
status_frame_ip(const uint8_t *p,size_t n)
{
 if(ep11_status!=1)return;
 struct status_record *r=status_push(2);if(!r)return;
 if(!n)return;
 r->ip_version=p[0]>>4;
 if(r->ip_version!=4 || n<20)return;
 unsigned ihl=(p[0]&15)*4,total=vayu_probe_be16(p+2);
 if(ihl<20 || ihl>n || total<ihl || total>n)return;
 r->ip_ok=true;r->protocol=p[9];r->ip_checksum=vayu_probe_sum(p,ihl,0)==0xffff;
 r->ref=boundary_diag==1 && boundary_session.valid && boundary_session.generation==boundary_session.probe_generation;
 r->src_match=r->ref && vayu_probe_be32(p+12)==boundary_session.dst;
 r->dst_match=r->ref && vayu_probe_be32(p+16)==boundary_session.src;
 if(p[9]!=1 || total-ihl<8)return;
 const uint8_t *icmp=p+ihl;size_t l4=total-ihl;
 r->icmp_type=icmp[0];r->icmp_code=icmp[1];r->icmp_checksum=vayu_probe_sum(icmp,l4,0)==0xffff;
 unsigned seq=vayu_probe_be16(icmp+6);
 r->probe_echo=r->src_match && r->dst_match && r->ip_checksum && r->icmp_checksum && !icmp[0] && !icmp[1] && vayu_probe_be16(icmp+4)==0x5601 && seq>=1 && seq<=4;
 if((icmp[0]==3 || icmp[0]==11 || icmp[0]==12) && r->ref && l4>=8+20+8){
  const uint8_t *q=icmp+8;unsigned h=(q[0]&15)*4;
  if((q[0]>>4)==4 && h>=20 && h+8<=l4-8 && q[9]==1){
   seq=vayu_probe_be16(q+h+6);
   r->quoted_probe=vayu_probe_be32(q+12)==boundary_session.src && vayu_probe_be32(q+16)==boundary_session.dst && q[h]==8 && q[h+1]==0 && vayu_probe_be16(q+h+4)==0x5601 && seq>=1 && seq<=4;
  }
 }
}
static void
status_receive_locked(struct channel *ch,const uint8_t *buffer,uint32_t length,uint32_t completion)
{
 status_completions++;status_completion_length=completion;
 const uint8_t *cursor=buffer;size_t remaining=length;struct vayu_status_event event;
 while(vayu_status_next(&status_stream,&cursor,&remaining,&event)){
  if(event.kind==VAYU_STATUS_RECORD){
   status_records++;if(event.source_only)status_source++;if(event.close)status_close++;
   struct status_record *r=status_push(0);if(r){r->status=event.status;r->stream_offset=event.offset;r->source_only=event.source_only;r->aggr_close=event.close;}
  }else if(event.kind==VAYU_STATUS_FRAME){status_frames++;receive_qmap(ch,event.frame,event.length,completion);}
  else{status_errors++;ch->dropped++;if(tx_diag==1)tx_diag_rx[1].drops++;struct status_record *r=status_push(3);if(r){r->phase=event.reason;r->status=event.status;}}
 }
}
void
vayu_ipa_status_deferred(void)
{
 if(ep11_status!=1 && ep2_status_modem!=1)return;
 for(unsigned quota=0;quota<16;quota++){
  struct status_record r;
  lck_mtx_lock(&ipa_data_lock);if(status_read==status_write){lck_mtx_unlock(&ipa_data_lock);break;}r=status_queue[status_read++%128];lck_mtx_unlock(&ipa_data_lock);
  if(r.kind==0){
   struct vayu_ipa_status *s=&r.status;
   status_log("ipa-status: t=%llu completed_in=%u completion_len=%u stream_off=%llu op=%#x fields_valid=%u source_only=%u close=%u\n",(unsigned long long)r.ms,r.completion,r.length,(unsigned long long)r.stream_offset,s->opcode,s->fields_valid,r.source_only,r.aggr_close);
   if(s->fields_valid){
    status_log("ipa-status: exc=%#x mask=%#x pkt_len=%u src=%u dst_valid=%u dst=%u flt_id=%#x flt_miss=%u rt_idx=%u rt_id=%#x rt_miss=%u ucp=%u hdr_local=%u hdr_off=%u\n",
        s->exception,s->mask,s->length,s->src,s->dst_valid,s->dst_valid?s->dst:0,s->filter_id,s->filter_miss,s->route_index,s->route_id,s->route_miss,s->ucp,s->header_local,s->header_offset);
   }
  }else if(r.kind==1){
   status_log("ipa-status: phase=%u t=%llu EP%u STATUS=%#x expected=%#x match=%u records=%llu frames=%llu source_only=%llu close=%llu errors=%llu\n",r.phase,(unsigned long long)r.ms,ep2_status_modem==1?2:11,r.reg,r.expected,r.reg==r.expected,(unsigned long long)r.records,(unsigned long long)r.frames,(unsigned long long)r.source,(unsigned long long)r.close,(unsigned long long)r.errors);
   status_log("ipa-status: phase=%u pending_stage=%u pending_bytes=%u want=%u poisoned=%u lost=%u trace_lost=%u\n",r.phase,r.stage,r.have,r.want,r.poisoned,status_lost,status_trace_lost);
  }else if(r.kind==2){
   status_log("ipa-status: IP version=%u valid=%u proto=%u type=%u code=%u ip_csum=%u icmp_csum=%u ref_valid=%u src_matches_target=%u dst_matches_wds=%u probe_echo=%u quoted_probe=%u\n",r.ip_version,r.ip_ok,r.protocol,r.icmp_type,r.icmp_code,r.ip_checksum,r.icmp_checksum,r.ref,r.src_match,r.dst_match,r.probe_echo,r.quoted_probe);
  }else status_log("ipa-status: framing_error=%u op=%#x poisoned=1 (1=QMAP-padding,2=invalid-GSI-event,3=unknown-opcode)\n",r.phase,r.status.opcode);
 }
}

static void
status_init(void)
{
 if(ep11_status!=1 && ep2_status_modem!=1)return;
 memset(&status_stream,0,sizeof(status_stream));status_read=status_write=status_seen=status_lost=status_phases=0;
 status_records=status_frames=status_source=status_close=status_errors=status_completions=0;status_completion_length=0;
 lck_mtx_lock(&status_trace_lock);status_trace_used=status_trace_lost=0;status_trace[0]=0;lck_mtx_unlock(&status_trace_lock);
 status_log("ipa-status: enabled [cell175] consumer=%u producer=%u status32, bounded stream, no raw payload\n",ep11_status,ep2_status_modem);
}
