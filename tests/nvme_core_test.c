#include "nvme.h"
#include <stdio.h>
#include <string.h>
static void p16(uint8_t*p,uint16_t v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static void p32(uint8_t*p,uint32_t v){for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(v>>(8u*i));}\nstatic void p64(uint8_t*p,uint64_t v){for(unsigned i=0;i<8;i++)p[i]=(uint8_t)(v>>(8u*i));}
#define T(x) do{if(!(x)){fprintf(stderr,"NVMe test failed line %d: %s\n",__LINE__,#x);return 1;}}while(0)
int main(void){
 struct pros_nvme_caps c;struct pros_nvme_controller_info ci;struct pros_nvme_namespace n;struct pros_nvme_command cmd;struct pros_nvme_completion cqe;struct pros_nvme_prp_plan p;uint8_t id[4096],ctrl[4096];uint64_t off;
 uint64_t cap=63u|(1ULL<<16)|(3ULL<<17)|(10ULL<<24)|(2ULL<<32)|(1ULL<<36)|(1ULL<<37);
 T(pros_nvme_decode_capabilities(cap,&c)==0);T(c.max_queue_entries==63u&&c.timeout_500ms==10u);
 T(c.doorbell_stride_shift==2u&&c.min_page_shift==12u&&c.max_page_shift==12u);
 T(c.contiguous_queues_required&&c.subsystem_reset_supported&&c.arbitration_mechanisms==3u);\n T(pros_nvme_decode_capabilities(cap|(1ULL<<19),&c)==PROS_NVME_OK&&c.arbitration_mechanisms==3u);
 memset(&cmd,0xA5,sizeof(cmd));
 T(pros_nvme_build_identify_command(&cmd,7u,0u,1u,0x1000u,0u)==PROS_NVME_OK);
 T(cmd.command_dword0==(0x06u|(7u<<16))&&cmd.namespace_id==0u&&cmd.command_dword10==1u&&cmd.data_pointer1==0x1000u);
 T(pros_nvme_build_identify_command(&cmd,1u,1u,1u,0x1000u,0u)==PROS_NVME_EINVAL);
 T(pros_nvme_build_identify_command(&cmd,1u,0u,1u,0x1001u,0u)==PROS_NVME_EINVAL);
 memset(&cqe,0,sizeof(cqe));cqe.status=1u;
 T(pros_nvme_completion_check(&cqe,1u)==PROS_NVME_OK);
 T(pros_nvme_completion_check(&cqe,0u)==PROS_NVME_EAGAIN);
 cqe.status=3u;T(pros_nvme_completion_check(&cqe,1u)==PROS_NVME_EIO);
 memset(ctrl,0,sizeof(ctrl));p16(ctrl,0x1234u);p16(ctrl+2,0x5678u);p32(ctrl+80,0x00010400u);
 ctrl[77]=4u;ctrl[512]=0x66u;ctrl[513]=0x44u;p32(ctrl+516,3u);p16(ctrl+256,1u);p16(ctrl+520,0x1Fu);ctrl[525]=1u;p32(ctrl+536,1u);
 T(pros_nvme_validate_controller(ctrl,&c,&ci)==PROS_NVME_OK);
 T(ci.vendor_id==0x1234u&&ci.namespace_count==3u&&ci.maximum_transfer_bytes==65536u&&ci.volatile_write_cache);
 ctrl[512]=0x55u;T(pros_nvme_validate_controller(ctrl,&c,&ci)==PROS_NVME_EUNSUPPORTED);
 ctrl[512]=0x66u;ctrl[77]=60u;T(pros_nvme_validate_controller(ctrl,&c,&ci)==PROS_NVME_EOVERFLOW);
 T(pros_nvme_decode_capabilities(5ULL<<48,&c)==PROS_NVME_EUNSUPPORTED);\n T(pros_nvme_decode_capabilities(15ULL<<52,&c)==PROS_NVME_OK&&c.max_page_shift==27u);
 memset(id,0,sizeof(id));p64(id,1000000);p64(id+8,900000);p64(id+16,500000);id[25]=0;id[26]=0;p16(id+128,0);id[130]=9;
 T(pros_nvme_validate_namespace(id,&n)==0);T(n.size_lbas==1000000&&n.logical_block_size==512u);\n id[29]=1;T(pros_nvme_validate_namespace(id,&n)==PROS_NVME_EUNSUPPORTED);id[29]=0;
 p64(id+8,1000001);T(pros_nvme_validate_namespace(id,&n)==PROS_NVME_EIO);
 memset(id,0,sizeof(id));p64(id,1);p64(id+8,1);p16(id+128,8);id[130]=9;
 T(pros_nvme_validate_namespace(id,&n)==PROS_NVME_EUNSUPPORTED);
 T(pros_nvme_plan_prps(0x1FF0,8192,4096,&p)==0);T(p.first_page_offset==4080&&p.data_page_count==3&&p.prp_list_entries==2);
 T(pros_nvme_plan_prps(0x2000,4096,4096,&p)==0&&p.data_page_count==1);
 T(pros_nvme_plan_prps(0x2000,0,4096,&p)==PROS_NVME_EINVAL);
 T(pros_nvme_plan_prps(0x2000,1,3000,&p)==PROS_NVME_EINVAL);\n T(pros_nvme_plan_prps(1ULL<<27,1ULL<<27,1u<<27,&p)==PROS_NVME_OK&&p.data_page_count==1u);
 T(pros_nvme_plan_prps(UINT64_MAX-3,8,4096,&p)==PROS_NVME_EINVAL);
 T(pros_nvme_doorbell_offset(0,0,0,&off)==0&&off==0x1000);
 T(pros_nvme_doorbell_offset(1,1,2,&off)==0&&off==0x1030);
 T(pros_nvme_doorbell_offset(1,2,2,&off)==PROS_NVME_EINVAL);\n T(pros_nvme_doorbell_offset(0,1,15,&off)==PROS_NVME_OK&&off==0x1000u+4ULL*32768ULL);\n T(pros_nvme_doorbell_offset(0,1,16,&off)==PROS_NVME_EINVAL);
 puts("ProsenjitOS NVMe core tests passed");return 0;
}
