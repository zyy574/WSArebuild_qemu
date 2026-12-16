p=r'hw\misc\goldfish_pipe.c'
s=open(p,encoding='utf-8').read()
old="""            int32_t status = 0;
            int32_t consumed_size = 0;
            if (send_buffers_count) {
                status = service_ops->guest_send(&pipe->host_pipe,"""
new="""            int32_t status = 0;
            int32_t consumed_size = 0;
            if (send_buffers_count) {
                fprintf(stderr, "[p0-v2-write] id=%u nbuf=%u sz0=%u cmd=%d\\n",
                        (unsigned)pipe->id, send_buffers_count,
                        (unsigned)send_buffers[0].size, (int)command);
                fflush(stderr);
            }
            if (send_buffers_count) {
                status = service_ops->guest_send(&pipe->host_pipe,"""
assert s.count(old)==1
s=s.replace(old,new)
old2="""            if (isCall) {
                pipe->command_buffer->rw_params.consumed_size = consumed_size;
                pipe->command_buffer->status = consumed_size > 0 ? 0 : status;"""
new2="""            if (send_buffers_count || recv_buffers_count) {
                fprintf(stderr, "[p0-v2-status] id=%u cmd=%d status=%d consumed=%d\\n",
                        (unsigned)pipe->id, (int)command, (int)status,
                        (int)consumed_size);
                fflush(stderr);
            }
            if (isCall) {
                pipe->command_buffer->rw_params.consumed_size = consumed_size;
                pipe->command_buffer->status = consumed_size > 0 ? 0 : status;"""
assert s.count(old2)==1
open(p,'w',encoding='utf-8',newline='').write(s.replace(old2,new2))
print('ok')
