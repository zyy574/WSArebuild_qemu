p=r'hw\misc\goldfish_pipe.c'
s=open(p,encoding='utf-8').read()
old="""static void pipeDevice_doOpenClose_v2(PipeDevice* dev, uint32_t id) {
    PipeCommand* commandBuffer = (PipeCommand*)map_guest_buffer("""
new="""static void pipeDevice_doOpenClose_v2(PipeDevice* dev, uint32_t id) {
    fprintf(stderr, "[p0-openv2] id=%u rw_params_max=%u\\n", (unsigned)id,
            (unsigned)dev->open_command->rw_params_max_count);
    fflush(stderr);
    PipeCommand* commandBuffer = (PipeCommand*)map_guest_buffer("""
assert s.count(old)==1
open(p,'w',encoding='utf-8',newline='').write(s.replace(old,new))
print('ok')
