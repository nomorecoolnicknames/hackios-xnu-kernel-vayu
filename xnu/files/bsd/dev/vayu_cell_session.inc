/* Included after data_request_ms: all sends below belong to data_thread. */
static uint32_t cell_session_diag, cell_dl_observe, cell_wda_get_first;
static LCK_GRP_DECLARE(session_group, "vayu-cell-session");
static LCK_MTX_DECLARE(cell_session_lock, &session_group);
static LCK_MTX_DECLARE(session_trace_lock, &session_group);
static char session_trace[131072];
static size_t session_trace_used;
static uint32_t session_trace_lost;
static struct session_record {
	struct vayu_session_ind ind;
	uint64_t ms;
	uint32_t generation, handle_generation, cleanup;
	uint16_t message;
	bool decoded, current;
} session_queue[64];
static uint32_t session_read, session_write, session_seen, session_lost;
static uint32_t session_registered_generation, session_registered_cleanup;
static bool session_registered;
static struct { bool pending, after, paired; uint32_t serial, done, generation, cleanup, handle; } session_probe;
static struct vayu_cell_wda_set_format_resp session_wda_set;
static uint32_t session_wda_generation, session_wda_cleanup;
static bool session_wda_valid;

static void
session_log(const char *format, ...) __printflike(1, 2);
static void
session_log(const char *format, ...)
{
	char line[300]; va_list list;
	if (cell_session_diag != 1 && cell_dl_observe != 1 && cell_wda_get_first != 1) return;
	va_start(list, format); vsnprintf(line, sizeof(line), format, list); va_end(list);
	lck_mtx_lock(&session_trace_lock);
	size_t n = strlen(line);
	if (n < sizeof(session_trace) - session_trace_used) {
		memcpy(session_trace + session_trace_used, line, n + 1); session_trace_used += n;
	} else session_trace_lost++;
	lck_mtx_unlock(&session_trace_lock);
	say("%s", line);
}
static int
session_sysctl SYSCTL_HANDLER_ARGS
{
	int ret;
	lck_mtx_lock(&session_trace_lock);
	ret = sysctl_handle_string(oidp, session_trace, sizeof(session_trace), req);
	lck_mtx_unlock(&session_trace_lock);
	return ret;
}
SYSCTL_PROC(_kern, OID_AUTO, vayu_cell_session_trace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, session_sysctl, "A", "CELL14 whitelisted WDS/WDA observations");

static void
session_indication(struct qmi_handle *qmi __unused, struct sockaddr_qrtr *from,
    struct qmi_txn *txn, const void *raw)
{
	if (cell_session_diag != 1 || !data.wds_there || from->sq_node != data.wds_node || from->sq_port != data.wds_port) return;
	const uint8_t *p = raw;
	if (txn->raw_length < 7 || (vayu_session_le16(p + 3) != 1 && vayu_session_le16(p + 3) != 0x22)) return;
	struct session_record r = { .ms = now_ms(), .generation = data.wds_generation,
	    .handle_generation = data.wds_handle_generation, .cleanup = data.cleanup_seq };
	r.decoded = vayu_session_decode_ex(p, txn->raw_length, &r.message, &r.ind, CELL_POLICY_PRIVATE);
	r.current = data.wds_there && !data.cleanup && !data.stop && !data.session_uncertain &&
	    r.generation == data.wds_generation && r.cleanup == data.cleanup_seq;
	lck_mtx_lock(&cell_session_lock);
	if (++session_seen > 64 || session_write - session_read >= 64) session_lost++;
	else session_queue[session_write++ % 64] = r;
	lck_mtx_unlock(&cell_session_lock);
}
static const struct qmi_msg_handler session_handlers[] = {
	{ .type = QMI_INDICATION, .any = true, .fn = session_indication }, { 0 }
};

static bool
session_current(uint32_t generation, uint32_t cleanup, uint32_t handle)
{
	return data.wds_there && generation == data.wds_generation && cleanup == data.cleanup_seq &&
	    handle == data.wds_handle && (!handle || data.wds_handle_generation == generation) && !data.cleanup && !data.stop && !data.session_uncertain;
}
static void
session_flush(void)
{
	for (unsigned i = 0; i < 8; i++) {
		struct session_record r;
		lck_mtx_lock(&cell_session_lock);
		if (session_read == session_write) { lck_mtx_unlock(&cell_session_lock); break; }
		r = session_queue[session_read++ % 64];
		lck_mtx_unlock(&cell_session_lock);
		bool current = r.current && r.generation == data.wds_generation && r.cleanup == data.cleanup_seq && !data.cleanup;
		session_log("cell-session: ind t=%llu gen=%u hgen=%u id=%#x decoded=%u current=%u valid=%#x lost=%u trace_lost=%u\n",
		    (unsigned long long)r.ms,r.generation,r.handle_generation,r.message,r.decoded,current,r.ind.valid,session_lost,session_trace_lost);
		if (!r.decoded) continue;
		struct vayu_session_ind *v = &r.ind;
		if (r.message == 0x22) {
			session_log("cell-session: PSS ind status_v=%u status=%u reconfig=%u end_v=%u end=%u verbose_v=%u type=%u reason=%d family_v=%u family=%u bearer_id_v=%u bearer_id=%u\n",
			    !!(v->valid&1),v->status,v->reconfig,!!(v->valid&2),v->end,!!(v->valid&4),v->reason_type,(int16_t)v->reason,!!(v->valid&8),v->family,!!(v->valid&16),v->bearer_id);
		} else {
			session_log("cell-session: event legacy_v=%u legacy=%u dormancy_v=%u dormancy=%u current_v=%u network=%u rat=%#x so=%#x call_v=%u call=%u ul_flow_v=%u ul_flow=%u\n",
			    !!(v->valid&32),v->legacy,!!(v->valid&64),v->dormancy,!!(v->valid&128),v->network,v->rat,v->so,!!(v->valid&256),v->call,!!(v->valid&512),v->flow);
			if (CELL_POLICY_PRIVATE) session_log("cell-session: event call_type_v=%u data_call_type=%u tethered_type=%u (absent=UNKNOWN)\n",!!(v->valid&1024),v->data_call_type,v->tethered_type);
		}
	}
}

static void
session_prepare(void)
{
	if (cell_session_diag != 1 || !data.wds_there || data.cleanup || data.stop || data.session_uncertain) return;
	uint32_t generation = data.wds_generation, cleanup = data.cleanup_seq, handle = data.wds_handle;
	if (session_registered && generation == session_registered_generation && cleanup == session_registered_cleanup) return;
	session_registered = true; session_registered_generation = generation; session_registered_cleanup = cleanup;
	/* Packet Service Status is unsolicited on this WDS owner. MM registers its local callback,
	 * not WDS 0x0003 (whose IDL only registers profile/IP-configuration changes). */
	session_log("cell-session: PSS handler registered t=%llu gen=%u hgen=%u unsolicited=1 remote_register=not-in-IDL\n",
	    (unsigned long long)now_ms(),generation,data.wds_handle_generation);
	struct vayu_session_events_req req = { 1,1,1,1,1 };
	struct vayu_cell_result_resp resp = { .result = { 0xffff,0xffff } };
	int ret = data_request_ms("WDS Set Event Report (session)",data.wds_node,data.wds_port,1,
	    vayu_session_events_req_ei,&req,vayu_cell_result_resp_ei,&resp,&resp.result,2000);
	session_log("cell-session: subscribe t=%llu gen=%u hgen=%u ret=%d result=%u error=%u current=%u bearer/dormancy/current/call/ULflow=1\n",
	    (unsigned long long)now_ms(),generation,data.wds_handle_generation,ret,resp.result.result,resp.result.error,session_current(generation,cleanup,handle));
}

static void
session_snapshot(const char *phase)
{
	if (cell_session_diag != 1) return;
	uint32_t generation=data.wds_generation, cleanup=data.cleanup_seq, handle=data.wds_handle, hgen=data.wds_handle_generation;
	static const uint16_t messages[] = { 0x22,0x44,0x30,0x2d };
	static const char *const names[] = { "PSS","current-bearer","dormancy","granted-QoS" };
	for (unsigned i=0;i<4;i++) {
		struct vayu_session_resp resp = { .result={0xffff,0xffff} };
		struct vayu_cell_wds_settings_req req = { .requested_settings=1u<<5 };
		const struct qmi_elem_info *ei = i==1?vayu_session_bearer_resp_ei:i==3?vayu_session_qos_resp_ei:vayu_session_byte_resp_ei;
		int ret=-ECANCELED;
		if (handle && session_current(generation,cleanup,handle)) ret=data_request_ms(names[i],data.wds_node,data.wds_port,messages[i],
		    i==3?vayu_cell_wds_settings_req_ei:NULL,i==3?&req:NULL,ei,&resp,&resp.result,2000);
		bool current=handle && session_current(generation,cleanup,handle), ok=ret==0 && current;
		session_log("cell-session: %s %s t=%llu gen=%u hgen=%u ret=%d result=%u error=%u current=%u valid=%u value=%u network=%u rat=%#x so=%#x qos_umts_v=%u class=%u qos_gprs_v=%u\n",
		    phase,names[i],(unsigned long long)now_ms(),generation,hgen,ret,resp.result.result,resp.result.error,current,
		    ok&&resp.valid,ok&&resp.valid?resp.value:0,ok&&resp.valid?resp.bearer.network:0,ok&&resp.valid?resp.bearer.rat:0,ok&&resp.valid?resp.bearer.so:0,
		    ok&&resp.umts_valid,ok&&resp.umts_valid?resp.umts[0]:0,ok&&resp.gprs_valid);
	}
	session_log("cell-session: %s t=%llu gen=%u hgen=%u reason_v=0 reason=not-in-Get-response-IDL ind_seen=%u ind_lost=%u trace_lost=%u\n",
	    phase,(unsigned long long)now_ms(),generation,hgen,session_seen,session_lost,session_trace_lost);
	session_flush();
}
static int
session_wda_get(uint32_t node, uint32_t port, struct vayu_cell_wda_set_format_resp *resp)
{
 struct vayu_session_wda_req req = { .endpoint={VAYU_CELL_ENDPOINT_EMBEDDED,VAYU_CELL_ENDPOINT_INTERFACE} };
 return data_request_ms("WDA Get Data Format (observe)",node,port,0x21,
     vayu_session_wda_req_ei,&req,vayu_cell_wda_set_format_resp_ei,resp,&resp->result,2000);
}
static bool
session_wda_pre_get(void)
{
 uint32_t generation=data.wds_generation,cleanup=data.cleanup_seq,node=data.wda_node,port=data.wda_port;
 struct vayu_cell_wda_set_format_resp r = { .result={0xffff,0xffff} };
 bool eligible=data.wda_there && data.dpm_there && !data.dpm_skip && !data.cleanup && !data.stop;
 int ret=-ECANCELED;bool saved=data.raw_want;
 if(eligible){data.raw_want=true;ret=session_wda_get(node,port,&r);data.raw_want=saved;}
 bool current=eligible && data.wda_there && generation==data.wds_generation && cleanup==data.cleanup_seq && node==data.wda_node && port==data.wda_port && !data.cleanup && !data.stop;
 bool ok=ret==0 && current;
 session_log("cell-wda-first: [cell174] pre-GET t=%llu gen=%u ret=%d res=%u err=%u current=%u dl_size_v=%u dl_size=%u\n",
     (unsigned long long)now_ms(),generation,ret,r.result.result,r.result.error,current,ok&&r.dl_size_valid,ok&&r.dl_size_valid?r.dl_size:0);
 session_log("cell-wda-first: fields llp_v=%u llp=%u ul_v=%u ul=%u ul_count_v=%u ul_count=%u ul_size_v=%u ul_size=%u dl_v=%u dl=%u dl_count_v=%u dl_count=%u flow_v=%u flow=%u\n",
     ok&&r.llp_valid,r.llp,ok&&r.ul_valid,r.ul,ok&&r.ul_datagrams_valid,r.ul_datagrams,ok&&r.ul_size_valid,r.ul_size,ok&&r.dl_valid,r.dl,ok&&r.dl_datagrams_valid,r.dl_datagrams,ok&&r.flow_valid,r.flow);
 /* Capture is private. Unknown/vendor TLV values are never emitted as raw hex. */
 size_t n=data.raw_length;
 if(eligible && n>=7 && n<=sizeof(data.raw_reply) && data.raw_reply[0]==QMI_RESPONSE && vayu_session_le16(data.raw_reply+3)==0x21 && vayu_session_le16(data.raw_reply+5)==n-7){
  for(size_t at=7;at+3<=n;){
   unsigned type=data.raw_reply[at],len=vayu_session_le16(data.raw_reply+at+1);at+=3;
   if(len>n-at)break;
   bool scalar=(type==2 && len==4) || ((type==0x10 || type==0x1b) && len==1) || (((type>=0x11 && type<=0x18) || type==0x1a) && len==4);
   if(scalar){char hex[13];size_t used=0;for(unsigned i=0;i<len;i++)used+=(size_t)snprintf(hex+used,sizeof(hex)-used,"%02x ",data.raw_reply[at+i]);session_log("cell-wda-first: pre-GET rx tlv=%#x len=%u bytes=%s\n",type,len,hex);}
   else session_log("cell-wda-first: pre-GET rx tlv=%#x len=%u value_suppressed=1\n",type,len);
   at+=len;
  }
 }else session_log("cell-wda-first: pre-GET raw_valid=0 truncated-or-unavailable=1\n");
 return current;
}
static void
session_wda_snapshot(const char *phase)
{
	if (cell_dl_observe != 1) return;
	struct vayu_cell_wda_set_format_resp resp = { .result={0xffff,0xffff} };
	uint32_t generation=data.wds_generation, cleanup=data.cleanup_seq, handle=data.wds_handle, node=data.wda_node, port=data.wda_port;
	int ret=-ECANCELED;
	if (data.wda_there && session_current(generation,cleanup,handle)) ret=session_wda_get(node,port,&resp);
	bool current=session_current(generation,cleanup,handle) && data.wda_there && node==data.wda_node && port==data.wda_port;
	bool ok=ret==0 && current;
	bool set_ok=session_wda_valid && session_wda_generation==generation && session_wda_cleanup==cleanup;
	session_log("cell-dlobs: WDA %s t=%llu gen=%u ret=%d result=%u error=%u current=%u TLV16=DL-max-size-u32-LE requested=%u set_v=%u set=%u get_v=%u get=%u equal_v=%u equal=%u\n",
	    phase,(unsigned long long)now_ms(),generation,ret,resp.result.result,resp.result.error,current,data.wda_dl_size,
	    set_ok&&session_wda_set.dl_size_valid,set_ok&&session_wda_set.dl_size_valid?session_wda_set.dl_size:0,
	    ok&&resp.dl_size_valid,ok&&resp.dl_size_valid?resp.dl_size:0,set_ok&&session_wda_set.dl_size_valid&&ok&&resp.dl_size_valid,
	    set_ok&&session_wda_set.dl_size_valid&&ok&&resp.dl_size_valid&&session_wda_set.dl_size==resp.dl_size);
	session_log("cell-dlobs: WDA fields valid=%u llp_v=%u llp=%u ul_v=%u ul=%u dl_v=%u dl=%u datagrams_v=%u datagrams=%u flow_v=%u flow=%u unsupported/timeout=UNKNOWN\n",
	    ok,ok&&resp.llp_valid,resp.llp,ok&&resp.ul_valid,resp.ul,ok&&resp.dl_valid,resp.dl,ok&&resp.dl_datagrams_valid,resp.dl_datagrams,ok&&resp.flow_valid,resp.flow);
}

/* The ping thread posts observations; it never becomes a second WDS owner. */
bool
vayu_cell_data_observe_probes(bool after)
{
	if (cell_session_diag != 1 && cell_dl_observe != 1 && cell_policy_diag != 1) return false;
	lck_mtx_lock(&cell_session_lock);
	if (session_probe.pending) { lck_mtx_unlock(&cell_session_lock); return true; }
	uint32_t serial=++session_probe.serial;
	session_probe.pending=true; session_probe.after=after;
	if (!after) {
		session_probe.paired=true; session_probe.generation=data.wds_generation;
		session_probe.cleanup=data.cleanup_seq; session_probe.handle=data.wds_handle;
	}
	lck_mtx_unlock(&cell_session_lock);
	for (unsigned ms=0;ms<(cell_policy_diag==1?40000u:15000u);ms+=100) {
		delay_for_interval(100,NSEC_PER_MSEC);
		lck_mtx_lock(&cell_session_lock);
		bool done=session_probe.done==serial;
		lck_mtx_unlock(&cell_session_lock);
		if (done) return true;
	}
	lck_mtx_lock(&cell_session_lock);
	if (session_probe.serial==serial) session_probe.pending=false;
	lck_mtx_unlock(&cell_session_lock);
	session_log("cell-session: probe %s owner_wait=TIMEOUT INVALID t=%llu gen=%u\n",after?"after":"before",(unsigned long long)now_ms(),data.wds_generation);
	return true;
}
static void
session_service(void)
{
	if (cell_session_diag==1) session_flush();
	lck_mtx_lock(&cell_session_lock);
	bool pending=session_probe.pending, after=session_probe.after, paired=session_probe.paired; uint32_t serial=session_probe.serial;
	uint32_t generation=session_probe.generation,cleanup=session_probe.cleanup,handle=session_probe.handle;
	lck_mtx_unlock(&cell_session_lock);
	if (!pending) return;
	if (paired && handle && data.stage==DATA_UP && session_current(generation,cleanup,handle)) {
		if (cell_dl_observe==1) vayu_ipa_dl_observe_request(after?3:2);
		if (after) session_snapshot("after-probe");
		session_wda_snapshot(after?"after-probe":"before-probe");
		if (after && cell_policy_diag==1) policy_snapshot("after-probe");
	} else session_log("cell-session: probe %s t=%llu gen=%u current=0 INVALID unpaired-or-stale-session\n",
	    after?"after":"before",(unsigned long long)now_ms(),generation);
	lck_mtx_lock(&cell_session_lock);
	if (session_probe.serial==serial) { session_probe.done=serial;session_probe.pending=false; }
	lck_mtx_unlock(&cell_session_lock);
}
