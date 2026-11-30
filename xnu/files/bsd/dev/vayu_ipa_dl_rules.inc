/* No CPU reads of IMEM, indirect header addresses, or DDR outside the allocated SMEM item. */
static uint32_t dl_rules, dl_rules_phases, dl_rules_relbase;
static uint8_t dl_rules_bytes[2][256];
static char dl_rules_trace[262144];
static size_t dl_rules_used;
static uint32_t dl_rules_lost, dl_rules_before[8];
static bool dl_rules_before_valid;
static LCK_GRP_DECLARE(dl_rules_group, "vayu-ipa-dl-rules");
static LCK_MTX_DECLARE(dl_rules_lock, &dl_rules_group);
static void
dl_rules_prefix(void)
{
 char line[128];
 int n=snprintf(line,sizeof(line),"vayu-dl-rules: [cell174] dl_rules=%u trace_lost=%u phases=%#x",dl_rules,dl_rules_lost,dl_rules_phases);
 memset(dl_rules_trace,' ',127);memcpy(dl_rules_trace,line,(size_t)n);dl_rules_trace[127]='\n';
 if(dl_rules_used<128){dl_rules_used=128;dl_rules_trace[128]=0;}
}
static void
dl_rules_log(const char *format, ...) __printflike(1, 2);
static void
dl_rules_log(const char *format, ...)
{
 char line[256];va_list list;
 va_start(list,format);int written=vsnprintf(line,sizeof(line),format,list);va_end(list);
 lck_mtx_lock(&dl_rules_lock);
 dl_rules_prefix();
 size_t n=strlen(line);
 if(written>=0 && (unsigned)written<sizeof(line) && n<sizeof(dl_rules_trace)-dl_rules_used){memcpy(dl_rules_trace+dl_rules_used,line,n+1);dl_rules_used+=n;}
 else dl_rules_lost++;
 dl_rules_prefix();
 lck_mtx_unlock(&dl_rules_lock);
 say("%s",line);
}
static int
dl_rules_sysctl SYSCTL_HANDLER_ARGS
{
 int ret;
 lck_mtx_lock(&dl_rules_lock);
 ret=sysctl_handle_string(oidp,dl_rules_trace,sizeof(dl_rules_trace),req);
 lck_mtx_unlock(&dl_rules_lock);
 return ret;
}
SYSCTL_PROC(_kern, OID_AUTO, vayu_ipa_dl_rules_trace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0,0,dl_rules_sysctl,"A","CELL15 read-only scalar rule headers");
static void
dl_rules_copy(const volatile uint8_t *base, uint32_t offset, uint8_t *to, unsigned n, bool sram)
{
 if(sram) for(unsigned i=0;i<n;i+=4){uint32_t v=*(const volatile uint32_t *)(base+offset+i);memcpy(to+i,&v,4);}
 else for(unsigned i=0;i<n;i++)to[i]=base[offset+i];
}
static void
dl_rules_fence(void)
{
#ifdef KERNEL
 __asm__ volatile("dmb sy" ::: "memory");
#else
 __asm__ volatile("" ::: "memory");
#endif
}
static void
dl_rules_header(unsigned phase, unsigned table, unsigned slot, unsigned rule, const struct vayu_dl_rule *r, uint32_t o)
{
 if(r->system) return; /* No following a header address, even inside SMEM. */
 unsigned off=(r->proc_ctx?0x7d0:0x688)+r->hdr_offset*(r->proc_ctx?32:4),n=r->proc_ctx?32:4;
 unsigned end=r->proc_ctx?0x9d0:0x7c8;
 if(off>end-n){dl_rules_log("vayu-dl-rules: ph=%u rt=%u_%s r=%u header_skip=1 reason=outside-header-region\n",phase,slot,flt_diag_names[table],rule);return;}
 uint8_t a[32],b[32];
 dl_rules_copy((const volatile uint8_t *)dl_sram,o+off,a,n,true);
 dl_rules_fence();
 dl_rules_copy((const volatile uint8_t *)dl_sram,o+off,b,n,true);
 bool stable=!memcmp(a,b,n);
 if(r->proc_ctx){
  /* HDR_ADD contains a physical header pointer; unknown proc-command parameters may contain payload. */
  dl_rules_log("vayu-dl-rules: ph=%u rt_pctx=%u_%s r=%u off=%#x read_bytes=32 stable=%u all_zero=%u raw_suppressed=1\n",
      phase,slot,flt_diag_names[table],rule,off,stable,!memcmp(a,(uint8_t[32]){0},32));
  if(stable) for(unsigned at=0,k=0;at+4<=32 && k<4;k++){
   unsigned type=a[at],len=a[at+1],value=a[at+2]|(unsigned)a[at+3]<<8;
   if(type==0 && !len && !value){dl_rules_log("vayu-dl-rules: ph=%u pctx_tlv=%u type=0 end=1\n",phase,k);break;}
   if(type==1 && len==8 && at+12<=32){dl_rules_log("vayu-dl-rules: ph=%u pctx_tlv=%u type=1 length=8 header_length=%u address_redacted=1\n",phase,k,value);at+=12;}
   else if(type==3){dl_rules_log("vayu-dl-rules: ph=%u pctx_tlv=%u type=3 length=%u command=%u params_suppressed=1\n",phase,k,len,value);break;}
   else {dl_rules_log("vayu-dl-rules: ph=%u pctx_tlv=%u recognized=0 raw_suppressed=1\n",phase,k);break;}
  }
 }else{
  bool qmap=stable && a[0]==0 && a[2]==0 && a[3]==0;
  dl_rules_log("vayu-dl-rules: ph=%u rt_hdr=%u_%s r=%u off=%#x read_bytes=4 stable=%u qmap_template=%u all_zero=%u\n",
      phase,slot,flt_diag_names[table],rule,off,stable,qmap,!memcmp(a,(uint8_t[4]){0},4));
  if(qmap)dl_rules_log("vayu-dl-rules: ph=%u rt_hdr_bytes=%02x %02x %02x %02x mux=%u\n",phase,a[0],a[1],a[2],a[3],a[1]);
 }
}
static void
dl_rules_table(unsigned phase,unsigned table,unsigned slot,uint64_t pointer,uint32_t o,uint64_t zero,
    uint64_t smem_phys,const volatile uint8_t *smem_virt,uint32_t smem_size)
{
 static const char *const kinds[]={"zero","local","smem497","imem","ddr_other","invalid"};
 struct vayu_dl_pointer p=dl_rules_relbase==1 ? vayu_dl_pointer_relbase(pointer,zero,smem_phys,smem_size,flt_diag_offsets[table],o) : vayu_dl_pointer(pointer,zero,smem_phys,smem_size);
 if(dl_rules_relbase==1 && (pointer&1)) {
  uint64_t rel=((pointer&~1ULL)/128)*8;
  dl_rules_log("vayu-dl-rules: [cell175] ph=%u tbl=%s slot=%u rel=%#llx final_off=%#llx range_valid=%u\n",phase,flt_diag_names[table],slot,(unsigned long long)rel,(unsigned long long)((uint64_t)o+flt_diag_offsets[table]+rel),!p.skip);
 }
 bool filter=table<4;
 if(p.skip){dl_rules_log("vayu-dl-rules: ph=%u tbl=%s slot=%u kind=%s off=%#x low_bits=%#x skip=1\n",phase,flt_diag_names[table],slot,kinds[p.kind],p.offset,p.low_bits);return;}
 unsigned n=p.available<256?p.available:256;n&=~7u;
 const volatile uint8_t *base=p.kind==VAYU_DL_LOCAL?(const volatile uint8_t *)dl_sram:smem_virt;
 uint32_t offset=p.offset+(p.kind==VAYU_DL_LOCAL?o:0);
 dl_rules_copy(base,offset,dl_rules_bytes[0],n,p.kind==VAYU_DL_LOCAL);
 dl_rules_fence();
 dl_rules_copy(base,offset,dl_rules_bytes[1],n,p.kind==VAYU_DL_LOCAL);
 dl_rules_fence();
 uint32_t at=o+flt_diag_offsets[table]+slot*8;
 uint32_t lo=*(const volatile uint32_t *)(dl_sram+at),hi=*(const volatile uint32_t *)(dl_sram+at+4);
 bool stable=!memcmp(dl_rules_bytes[0],dl_rules_bytes[1],n) && pointer==(lo|(uint64_t)hi<<32);
 struct vayu_dl_table t={0};if(stable)t=vayu_dl_parse(dl_rules_bytes[0],n,filter);
 dl_rules_log("vayu-dl-rules: ph=%u tbl=%s slot=%u kind=%s off=%#x low_bits=%#x skip=0 stable=%u nrules=%u bytes=%u read_bytes=%u end=%u truncated=%u\n",
     phase,flt_diag_names[table],slot,kinds[p.kind],p.offset,p.low_bits,stable,t.count,t.bytes,n,t.terminated,t.truncated);
 for(unsigned i=0;i<t.count;i++){
  struct vayu_dl_rule *r=&t.rules[i];
  if(filter)dl_rules_log("vayu-dl-rules: ph=%u flt=ep%u_%s r=%u len=%u act=%u rt_idx=%u en_rule=%#x retain=%u prio=%u rid=%#x\n",
      phase,slot==3?2:3,flt_diag_names[table],i,r->length,r->action,r->rt_index,r->en,r->retain,r->priority,r->id);
  else{
   dl_rules_log("vayu-dl-rules: ph=%u rt=%u_%s r=%u len=%u dst_ep=%u sys=%u hdr_off=%u pctx=%u retain=%u prio=%u rid=%#x en_rule=%#x\n",
       phase,slot,flt_diag_names[table],i,r->length,r->dst,r->system,r->hdr_offset,r->proc_ctx,r->retain,r->priority,r->id,r->en);
   dl_rules_header(phase,table,slot,i,r,o);
  }
 }
}
static void
dl_rules_snapshot(unsigned phase,uint32_t o,const uint64_t pointers[8][15],uint64_t zero)
{
 if(dl_rules!=1 || (phase!=1 && phase!=3) || (dl_rules_phases&(1u<<phase)) || !prepared || stopping) return;
 dl_rules_phases|=1u<<phase;
 dl_rules_log("vayu-dl-rules: ph=%u begin_ms=%llu read_only=1 equation_values_logged=0\n",phase,(unsigned long long)flt_diag_now_ms());
 if(!dl_sram || (o&7) || o>IPA_SRAM_SIZE-0x23fc){dl_rules_log("vayu-dl-rules: ph=%u skip=1 reason=SRAM-window\n",phase);return;}
 uint32_t fsr=0;uint64_t far=0;
 bool cb=vayu_ipa_smmu_cb6_read(&fsr,&far);
 dl_rules_log("vayu-dl-rules: ph=%u smmu_cb6 valid=%u fsr=%#x err_bits=%#x far=%#llx\n",phase,cb,fsr,fsr&0xc00001fe,(unsigned long long)far);
 uint8_t raw[32],again[32];uint32_t drops[8];
 dl_rules_copy((const volatile uint8_t *)dl_sram,o+0x13d0,raw,32,true);
 dl_rules_fence();
 dl_rules_copy((const volatile uint8_t *)dl_sram,o+0x13d0,again,32,true);
 bool stable=!memcmp(raw,again,32);
 for(unsigned i=0;i<8;i++){
  memcpy(&drops[i],raw+4*i,4);
  bool paired=phase==3 && stable && dl_rules_before_valid;
  dl_rules_log("vayu-dl-rules: ph=%u stats_drop idx=%u stable=%u value=%u delta_valid=%u delta=%u counter_semantics=unconfirmed\n",
      phase,i,stable,drops[i],paired,paired?(uint32_t)(drops[i]-dl_rules_before[i]):0);
 }
 if(phase==1){memcpy(dl_rules_before,drops,sizeof(drops));dl_rules_before_valid=stable;}
 uint64_t smem_phys=0;const volatile uint8_t *smem_virt=NULL;uint32_t smem_size=0;
 bool smem=vayu_ipa_filter_smem(&smem_phys,&smem_virt,&smem_size);
 if(!smem){smem_phys=0;smem_size=0;}
 dl_rules_log("vayu-dl-rules: ph=%u smem497_valid=%u size=%u\n",phase,smem,smem_size);
 for(unsigned t=0;t<8;t++){
  if(t<4 && pointers[t][0]!=0x79e){dl_rules_log("vayu-dl-rules: ph=%u tbl=%s skip=1 reason=filter-bitmap\n",phase,flt_diag_names[t]);continue;}
  for(unsigned s=t<4?3:0;s<(t<4?5u:8u);s++)dl_rules_table(phase,t,s,pointers[t][s],o,zero,smem_phys,smem_virt,smem_size);
 }
 dl_rules_log("vayu-dl-rules: ph=%u end_ms=%llu trace_lost=%u\n",phase,(unsigned long long)flt_diag_now_ms(),dl_rules_lost);
}
