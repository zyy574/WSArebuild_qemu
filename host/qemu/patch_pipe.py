import io
p=r'hw\misc\goldfish_pipe.c'
s=open(p,encoding='utf-8').read()
old="""    uint64_t command_buffer_addr;
    PipeCommand* command_buffer;
    uint32_t rw_params_max_count;"""
new="""    uint64_t command_buffer_addr;
    PipeCommand* command_buffer;
    uint32_t rw_params_max_count;
    int dbg_connect_logged;   /* P0: 只抓一次 guest 的首个连接串（pipe:xxx） */"""
assert s.count(old)==1
s=s.replace(old,new)
old2="""        buffer.size = dev->size;
        dev->status = service_ops->guest_send(&pipe->host_pipe, &buffer, 1);"""
new2="""        buffer.size = dev->size;
        if (!pipe->dbg_connect_logged && dev->size > 0) {
            char hex[3 * 64 + 4];
            int hn = 0;
            size_t n = dev->size < 63 ? (size_t)dev->size : 63;
            for (size_t i = 0; i < n && hn < (int)sizeof(hex) - 4; ++i) {
                hn += snprintf(hex + hn, sizeof(hex) - hn, "%02x ",
                               (unsigned char)buffer.data[i]);
            }
            hex[hn] = 0;
            fprintf(stderr, "[p0-pipe-connect] first write size=%u bytes=%s |ascii=%s\\n",
                    (unsigned)dev->size, hex, (const char*)buffer.data);
            fflush(stderr);
            pipe->dbg_connect_logged = 1;
        }
        dev->status = service_ops->guest_send(&pipe->host_pipe, &buffer, 1);"""
assert s.count(old2)==1
s=s.replace(old2,new2)
open(p,'w',encoding='utf-8',newline='').write(s)
print('patched')
