p=r'hw\misc\goldfish_pipe.c'
s=open(p,encoding='utf-8').read()
old="""            if (send_buffers_count) {
                fprintf(stderr, "[p0-v2-write] id=%u nbuf=%u sz0=%u cmd=%d\\n",
                        (unsigned)pipe->id, send_buffers_count,
                        (unsigned)send_buffers[0].size, (int)command);
                fflush(stderr);
            }"""
new="""            if (send_buffers_count) {
                static unsigned char seenId[64];
                static int seenInit = 0;
                if (!seenInit) { memset(seenId, 0, sizeof(seenId)); seenInit = 1; }
                if (pipe->id < 64 && !seenId[pipe->id]) {
                    seenId[pipe->id] = 1;
                    const char* d = (const char*)send_buffers[0].data;
                    unsigned sz = (unsigned)send_buffers[0].size;
                    if (sz > 48) sz = 48;
                    fprintf(stderr, "[p0-v2-first] id=%u cmd=%d sz=%u data=[",
                            (unsigned)pipe->id, (int)command,
                            (unsigned)send_buffers[0].size);
                    for (unsigned k = 0; k < sz; ++k) {
                        char c = d[k];
                        fputc((c >= 32 && c < 127) ? c : '.', stderr);
                    }
                    fprintf(stderr, "]\\n");
                    fflush(stderr);
                }
            }"""
assert s.count(old)==1
open(p,'w',encoding='utf-8',newline='').write(s.replace(old,new))
print('ok')
