p='hw/misc/p0_vsock_device.c'
s=open(p,encoding='utf-8').read()
s=s.replace('''            p0_pipe_send(&st->pipe, (void *)(request + 1), request->len);''','''            {
                const int r = p0_pipe_send(&st->pipe, (void *)(request + 1),
                                           request->len);
                fprintf(stderr, "[p0-vsock] RW len=%u send=%d first=[%.*s]\\n",
                        (unsigned)request->len, r,
                        request->len > 32 ? 32 : (int)request->len,
                        (const char *)(request + 1));
                fflush(stderr);
            }''')
s=s.replace('''            struct virtio_vsock_hdr hdr = p0_hdr(st, op, 0);
            iov_from_buf(e->in_sg, e->in_num, 0, &hdr, sizeof(hdr));''','''            struct virtio_vsock_hdr hdr = p0_hdr(st, op, 0);
            fprintf(stderr, "[p0-vsock] tx op=%s to guest\\n", p0_op2str(op));
            fflush(stderr);
            iov_from_buf(e->in_sg, e->in_num, 0, &hdr, sizeof(hdr));''')
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
