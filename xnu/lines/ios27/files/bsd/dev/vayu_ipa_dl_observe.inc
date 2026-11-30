/* Read only the already-used AP register/table windows; never follow a modem pointer. */
static uint32_t dl_observe;
static vm_offset_t dl_sram;
static bool dl_map_attempted;
static uint32_t dl_pending, dl_snapshots;
static uint64_t dl_requested[4];
#include "vayu_ipa_dl_rules.inc"
static struct dl_rx_counts {
	uint64_t completions, bytes, invalid, raw;
	uint32_t last_length, max_length;
	struct { uint64_t frames, bytes, data, commands, next, unbound; } mux[256];
} dl_rx[2], dl_rx_copy[2];
static char dl_trace[131072];
static size_t dl_trace_used;
static uint32_t dl_trace_lost;
static LCK_GRP_DECLARE(dl_group, "vayu-ipa-dl-observe");
static LCK_MTX_DECLARE(dl_trace_lock, &dl_group);
static void
dl_log(const char *format, ...) __printflike(1, 2);
static void
dl_log(const char *format, ...)
{
	char line[256]; va_list list;
	va_start(list,format); vsnprintf(line,sizeof(line),format,list); va_end(list);
	lck_mtx_lock(&dl_trace_lock);
	size_t n=strlen(line);
	if (n<sizeof(dl_trace)-dl_trace_used) { memcpy(dl_trace+dl_trace_used,line,n+1);dl_trace_used+=n; }
	else dl_trace_lost++;
	lck_mtx_unlock(&dl_trace_lock);
	say("%s",line);
}
static int
dl_sysctl SYSCTL_HANDLER_ARGS
{
	int ret;
	lck_mtx_lock(&dl_trace_lock);
	ret=sysctl_handle_string(oidp,dl_trace,sizeof(dl_trace),req);
	lck_mtx_unlock(&dl_trace_lock);
	return ret;
}
SYSCTL_PROC(_kern, OID_AUTO, vayu_ipa_dl_trace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, dl_sysctl, "A", "CELL14 bounded read-only DL metadata");

void
vayu_ipa_dl_observe_request(unsigned phase)
{
	if (dl_observe!=1 || phase>3) return;
	lck_mtx_lock(&ipa_data_lock);
	dl_pending|=1u<<phase; dl_requested[phase]=flt_diag_now_ms();
	lck_mtx_unlock(&ipa_data_lock);
}

void
vayu_ipa_dl_observe_deferred(void)
{
	if (dl_observe!=1) return;
	struct { uint32_t cfg[2], ch[8], ev[8], next,done,events,slots,buffer_size; uint64_t packets,bytes,errors,drops; bool valid; } ring[NCHANNELS];
	uint32_t ep[3][6],route=0,o=0; bool tables=false;
	uint64_t requested=0,at=flt_diag_now_ms(); unsigned phase=0;
	static uint64_t pointers[8][15];
	lck_mtx_lock(&ipa_data_lock);
	if (!prepared || stopping || !ipa_regs || !gsi_regs || dl_snapshots>=8 || !dl_pending) { lck_mtx_unlock(&ipa_data_lock); return; }
	while (!(dl_pending&(1u<<phase))) phase++;
	dl_pending&=~(1u<<phase); requested=dl_requested[phase]; dl_snapshots++;
	static const unsigned endpoints[]={3,10,11};
	for (unsigned j=0;j<3;j++) {
		unsigned e=endpoints[j];
		const uint32_t off[]={ENDP_HDR(e),ENDP_HDR_EXT(e),ENDP_METADATA_MASK(e),ENDP_MODE(e),ENDP_AGGR(e),ENDP_STATUS(e)};
		for(unsigned i=0;i<6;i++) ep[j][i]=*(volatile uint32_t *)(ipa_regs+off[i]);
	}
	route=*(volatile uint32_t *)(ipa_regs+0x48);
	memset(ring,0,sizeof(ring));
	for(unsigned j=0;j<NCHANNELS;j++) {
		struct channel *ch=&channels[j];
		ring[j].valid=ch->started && ch->event_id<max_event_rings;
		ring[j].next=ch->next;ring[j].done=ch->done;ring[j].events=ch->events;ring[j].slots=ch->slots;ring[j].buffer_size=ch->buffer_size;
		ring[j].packets=ch->packets;ring[j].bytes=ch->bytes;ring[j].errors=ch->errors;ring[j].drops=ch->dropped;
		if(!ring[j].valid) continue;
		for(unsigned i=0;i<8;i++) {
			ring[j].ch[i]=*(volatile uint32_t *)(gsi_regs+CH_CNTXT(ch->id,i));
			ring[j].ev[i]=*(volatile uint32_t *)(gsi_regs+EV_CNTXT(ch->event_id,i));
		}
	}
	memcpy(dl_rx_copy,dl_rx,sizeof(dl_rx));
	o=vayu_ipa_restricted_bytes();
	if(vayu_ipa_sram_base()==0x1e47000 && !(o&7) && o<=IPA_SRAM_SIZE-0x680) {
		if(!dl_map_attempted) { dl_map_attempted=true;dl_sram=ml_io_map_unmappable(vayu_ipa_sram_base(),IPA_SRAM_SIZE,VM_WIMG_IO); }
		if(dl_sram) {
			tables=true;
			for(unsigned t=0;t<8;t++) for(unsigned i=0;i<(t<4?9u:15u);i++) {
				uint32_t a=o+flt_diag_offsets[t]+8*i;
				uint32_t lo=*(volatile uint32_t *)(dl_sram+a),hi=*(volatile uint32_t *)(dl_sram+a+4);
				pointers[t][i]=lo|(uint64_t)hi<<32;
			}
		}
	}
	uint64_t zero=zero_rule.phys;
	lck_mtx_unlock(&ipa_data_lock);
	dl_log("ipa-dlobs: snapshot=%u phase=%u requested_ms=%llu begin_ms=%llu end_ms=%llu non_atomic=1 trace_lost=%u tables_v=%u restricted=%u route=%#x zero_rule=%#llx\n",
	    dl_snapshots,phase,(unsigned long long)requested,(unsigned long long)at,(unsigned long long)flt_diag_now_ms(),dl_trace_lost,tables,o,route,(unsigned long long)zero);
	dl_log("ipa-dlobs: modem_ingress_hw_counter_v=0 reason=no-confirmed-safe-counter-map EP3=Q6_WAN_PROD config-only; WDS-accounting-is-separate\n");
	for(unsigned j=0;j<3;j++) dl_log("ipa-dlobs: EP%u hdr=%#x ext=%#x metadata_mask=%#x mode=%#x aggr=%#x status=%#x\n",endpoints[j],ep[j][0],ep[j][1],ep[j][2],ep[j][3],ep[j][4],ep[j][5]);
	for(unsigned j=0;j<NCHANNELS;j++) {
		dl_log("ipa-dlobs: %s valid=%u slots=%u buf=%u next=%u done=%u events=%u packets=%llu bytes=%llu errors=%llu drops=%llu\n",
		    channels[j].name,ring[j].valid,ring[j].slots,ring[j].buffer_size,ring[j].next,ring[j].done,ring[j].events,
		    (unsigned long long)ring[j].packets,(unsigned long long)ring[j].bytes,(unsigned long long)ring[j].errors,(unsigned long long)ring[j].drops);
		if(ring[j].valid) dl_log("ipa-dlobs: %s CH cfg=%#x len=%#x base=%#x:%08x rp=%#x:%08x wp=%#x:%08x EV cfg=%#x len=%#x base=%#x:%08x rp=%#x:%08x wp=%#x:%08x\n",
		    channels[j].name,ring[j].ch[0],ring[j].ch[1],ring[j].ch[3],ring[j].ch[2],ring[j].ch[5],ring[j].ch[4],ring[j].ch[7],ring[j].ch[6],
		    ring[j].ev[0],ring[j].ev[1],ring[j].ev[3],ring[j].ev[2],ring[j].ev[5],ring[j].ev[4],ring[j].ev[7],ring[j].ev[6]);
	}
	if(tables) for(unsigned t=0;t<8;t++) for(unsigned i=0;i<(t<4?9u:15u);i++) {
		uint64_t p=pointers[t][i];
		dl_log("ipa-dlobs: table=%s slot=%u owner=%s pointer=%#llx zero_rule=%u zero=%u indirect_read=0\n",flt_diag_names[t],i,
		    t<4?(i==0?"bitmap":"endpoint-slot"):i<8?"modem":"AP",(unsigned long long)p,p==zero,p==0);
	}
	for(unsigned j=0;j<2;j++) {
		struct dl_rx_counts *r=&dl_rx_copy[j]; unsigned printed=0,omitted=0;
		dl_log("ipa-dlobs: RX %s completions=%llu bytes=%llu last_len=%u max_len=%u parse_fail=%llu raw_frames=%llu before-mux-drop=1\n",j?"WAN":"LAN",
		    (unsigned long long)r->completions,(unsigned long long)r->bytes,r->last_length,r->max_length,(unsigned long long)r->invalid,(unsigned long long)r->raw);
		for(unsigned m=0;m<256;m++) if(r->mux[m].frames) {
			if(printed++>=32) { omitted++;continue; }
			dl_log("ipa-dlobs: RX %s mux=%u frames=%llu bytes=%llu data=%llu commands=%llu next=%llu unbound=%llu\n",j?"WAN":"LAN",m,
			    (unsigned long long)r->mux[m].frames,(unsigned long long)r->mux[m].bytes,(unsigned long long)r->mux[m].data,
			    (unsigned long long)r->mux[m].commands,(unsigned long long)r->mux[m].next,(unsigned long long)r->mux[m].unbound);
		}
		dl_log("ipa-dlobs: RX %s omitted_mux=%u snapshot_limit=8\n",j?"WAN":"LAN",omitted);
	}
	if(tables && dl_rules==1) dl_rules_snapshot(phase,o,pointers,zero);
	status_capture(phase);
}
