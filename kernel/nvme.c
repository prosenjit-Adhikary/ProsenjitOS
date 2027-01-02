#include "nvme.h"
static uint16_t le16(const uint8_t*p){return (uint16_t)p[0]|(uint16_t)((uint16_t)p[1]<<8);}
static uint32_t le32(const uint8_t*p){return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static uint64_t le64(const uint8_t*p){return (uint64_t)le32(p)|((uint64_t)le32(p+4)<<32);}

int pros_nvme_is_controller(const struct pros_pci_device *device)
{
 if(!device||device->slot>=32u||device->function>=8u)return 0;
 return device->class_code==PROS_NVME_PCI_CLASS&&
        device->subclass==PROS_NVME_PCI_SUBCLASS&&
        device->prog_if==PROS_NVME_PCI_PROGIF&&
        (device->header_type&0x7Fu)==0u;
}
int pros_nvme_validate_live_identity(const struct pros_pci_device *device,
                                     uint32_t live_id_word,
                                     uint32_t live_class_word,
                                     uint32_t live_header_word)
{
 uint16_t vendor=(uint16_t)live_id_word,product=(uint16_t)(live_id_word>>16);
 uint8_t class_code=(uint8_t)(live_class_word>>24);
 uint8_t subclass=(uint8_t)(live_class_word>>16);
 uint8_t prog_if=(uint8_t)(live_class_word>>8);
 uint8_t header=(uint8_t)((live_header_word>>16)&0x7Fu);
 if(!pros_nvme_is_controller(device))return PROS_NVME_EINVAL;
 if(vendor==0u||vendor==0xFFFFu||product==0xFFFFu||
    vendor!=device->vendor_id||product!=device->device_id||
    class_code!=PROS_NVME_PCI_CLASS||subclass!=PROS_NVME_PCI_SUBCLASS||
    prog_if!=PROS_NVME_PCI_PROGIF||class_code!=device->class_code||
    subclass!=device->subclass||prog_if!=device->prog_if||
    header!=(device->header_type&0x7Fu)||header!=0u)
  return PROS_NVME_EIO;
 return PROS_NVME_OK;
}

static uint32_t nvme_mmio_read32(uint64_t base,uint32_t offset)
{
 uint32_t value=*(volatile const uint32_t *)(uintptr_t)(base+offset);
 __asm__ volatile("lfence" : : : "memory");
 return value;
}
static uint64_t nvme_mmio_read64(uint64_t base,uint32_t offset)
{
 uint64_t value=*(volatile const uint64_t *)(uintptr_t)(base+offset);
 __asm__ volatile("lfence" : : : "memory");
 return value;
}
static int nvme_bar_same(const struct pros_pci_bar_assignment*a,
                         const struct pros_pci_bar_assignment*b)
{
 return a&&b&&a->base==b->base&&a->vendor_id==b->vendor_id&&
  a->device_id==b->device_id&&a->bus==b->bus&&a->slot==b->slot&&
  a->function==b->function&&a->bar_index==b->bar_index&&
  a->is_io==b->is_io&&a->is_64bit==b->is_64bit&&
  a->prefetchable==b->prefetchable;
}
int pros_nvme_probe_pci(const struct pros_pci_device *device,
                        struct pros_nvme_pci_probe *probe)
{
 struct pros_pci_bar_assignment bar={0},after={0};
 struct pros_pci_mmio_bar mapped={0};
 struct pros_nvme_pci_probe result={0};
 uint32_t live_id=0u,live_class=0u,live_header=0u;
 uint32_t after_id=0u,after_class=0u,after_header=0u;
 uint8_t selected_mps;
 int rc;
 if(!device||!probe)return PROS_NVME_EINVAL;
 *probe=(struct pros_nvme_pci_probe){0};
 if(!pros_nvme_is_controller(device))return PROS_NVME_ENODEV;
 if(pci_config_read32(device->bus,device->slot,device->function,0u,&live_id)!=PROS_PCI_OK||
    pci_config_read32(device->bus,device->slot,device->function,0x08u,&live_class)!=PROS_PCI_OK||
    pci_config_read32(device->bus,device->slot,device->function,0x0Cu,&live_header)!=PROS_PCI_OK)
  return PROS_NVME_EIO;
 if(pros_nvme_validate_live_identity(device,live_id,live_class,live_header)!=PROS_NVME_OK)
  return PROS_NVME_EIO;
 if(pci_read_bar_assignment(device,0u,&bar)!=PROS_PCI_OK||
    bar.bar_index!=0u||bar.is_io||bar.base==0u||
    (bar.base&0xFFFu)||bar.base>UINT64_MAX-0x1000u||
    (bar.command&4u))return PROS_NVME_EIO;
 rc=pci_map_nvme_register_page(device,&bar,&mapped);
 if(rc!=PROS_PCI_OK)return rc==PROS_PCI_EUNSUPPORTED?PROS_NVME_EUNSUPPORTED:PROS_NVME_EIO;
 result.capabilities=nvme_mmio_read64(mapped.virtual_address,0x00u);
 result.version=nvme_mmio_read32(mapped.virtual_address,0x08u);
 result.controller_config=nvme_mmio_read32(mapped.virtual_address,0x14u);
 result.controller_status=nvme_mmio_read32(mapped.virtual_address,0x1Cu);
 rc=pci_read_bar_assignment(device,0u,&after);
 if(pci_config_read32(device->bus,device->slot,device->function,0u,&after_id)!=PROS_PCI_OK||
    pci_config_read32(device->bus,device->slot,device->function,0x08u,&after_class)!=PROS_PCI_OK||
    pci_config_read32(device->bus,device->slot,device->function,0x0Cu,&after_header)!=PROS_PCI_OK)
  rc=PROS_PCI_EIO;
 if(rc!=PROS_PCI_OK||!nvme_bar_same(&bar,&after)||
    pros_nvme_validate_live_identity(device,after_id,after_class,after_header)!=PROS_NVME_OK){
  pci_unmap_mmio_bar(&mapped);return PROS_NVME_EIO;
 }
 pci_unmap_mmio_bar(&mapped);
 if(result.capabilities==UINT64_MAX||result.version==UINT32_MAX||
    result.controller_config==UINT32_MAX||result.controller_status==UINT32_MAX)
  return PROS_NVME_EIO;
 rc=pros_nvme_decode_capabilities(result.capabilities,&result.caps);
 if(rc!=PROS_NVME_OK||result.caps.max_queue_entries<1u||
    ((result.version>>16)&0xFFFFu)==0u)
  return PROS_NVME_EUNSUPPORTED;
 result.enabled=(uint8_t)(result.controller_config&1u);
 result.ready=(uint8_t)(result.controller_status&1u);
 if(result.controller_status&(1u<<1))return PROS_NVME_EIO;
 if(result.enabled!=result.ready)return PROS_NVME_ESTATE;
 if(result.enabled){
  selected_mps=(uint8_t)((result.controller_config>>7)&15u);
  if(selected_mps<(uint8_t)(result.caps.min_page_shift-12u)||
     selected_mps>(uint8_t)(result.caps.max_page_shift-12u)||
     ((result.controller_config>>16)&15u)!=6u||
     ((result.controller_config>>20)&15u)!=4u)
   return PROS_NVME_EUNSUPPORTED;
 }
 result.pci=*device;result.bar0_physical=bar.base;*probe=result;
 return PROS_NVME_OK;
}
int pros_nvme_discover(const struct pros_pci_device *inventory,
                       uint32_t inventory_count,
                       struct pros_pci_device *controllers,
                       uint32_t capacity,uint32_t *controller_count)
{
 uint32_t found=0u;
 if(!controller_count||(!inventory&&inventory_count)||
    (!controllers&&capacity))return PROS_NVME_EINVAL;
 *controller_count=0u;
 if(inventory_count>PROS_PCI_MAX_DEVICES||capacity>PROS_NVME_MAX_CONTROLLERS)
  return PROS_NVME_EINVAL;
 for(uint32_t i=0u;i<inventory_count;i++){
  if(!pros_nvme_is_controller(&inventory[i]))continue;
  if(found>=capacity)return PROS_NVME_EOVERFLOW;
  for(uint32_t j=0u;j<found;j++)
   if(controllers[j].bus==inventory[i].bus&&
      controllers[j].slot==inventory[i].slot&&
      controllers[j].function==inventory[i].function)
    return PROS_NVME_EIO;
  controllers[found++]=inventory[i];
 }
 *controller_count=found;
 return PROS_NVME_OK;
}
int pros_nvme_decode_capabilities(uint64_t cap,struct pros_nvme_caps*out){
 struct pros_nvme_caps v; uint8_t min=(uint8_t)((cap>>48)&15u),max=(uint8_t)((cap>>52)&15u);
 if(!out)return PROS_NVME_EINVAL;
 if(min>max)return PROS_NVME_EUNSUPPORTED;
 v.max_queue_entries=(uint16_t)cap; v.contiguous_queues_required=(uint8_t)((cap>>16)&1u);
 v.arbitration_mechanisms=(uint8_t)((cap>>17)&3u); v.timeout_500ms=(uint8_t)(cap>>24);
 v.doorbell_stride_shift=(uint8_t)((cap>>32)&15u); v.subsystem_reset_supported=(uint8_t)((cap>>36)&1u);
 v.command_sets=(uint8_t)((cap>>37)&255u); v.boot_partition_supported=(uint8_t)((cap>>45)&1u);
 v.min_page_shift=(uint8_t)(12u+min); v.max_page_shift=(uint8_t)(12u+max); *out=v; return PROS_NVME_OK;
}
int pros_nvme_validate_controller(const uint8_t id[4096],const struct pros_nvme_caps*caps,struct pros_nvme_controller_info*out){
 struct pros_nvme_controller_info v; uint8_t mdts,sq,cq; uint32_t exponent;
 if(!id||!caps||!out)return PROS_NVME_EINVAL;
 v.vendor_id=le16(id);v.subsystem_vendor_id=le16(id+2);v.version=le32(id+80);
 mdts=id[77];sq=id[512];cq=id[513];
 if(v.vendor_id==0u||v.vendor_id==0xFFFFu||v.version==0u||
    (caps->command_sets&1u)==0u)return PROS_NVME_EUNSUPPORTED;
 v.sq_entry_min=(uint8_t)(sq&15u);v.sq_entry_max=(uint8_t)(sq>>4);
 v.cq_entry_min=(uint8_t)(cq&15u);v.cq_entry_max=(uint8_t)(cq>>4);
 if(v.sq_entry_min>6u||v.sq_entry_max<6u||v.cq_entry_min>4u||v.cq_entry_max<4u)
  return PROS_NVME_EUNSUPPORTED;
 v.namespace_count=le32(id+516);v.optional_admin_commands=le16(id+256);
 v.optional_nvm_commands=le16(id+520);v.volatile_write_cache=(uint8_t)(id[525]&1u);
 v.sgl_support=le32(id+536);v.mdts=mdts;v.maximum_transfer_bytes=0u;
 if(mdts){exponent=12u+(uint32_t)caps->min_page_shift-12u+(uint32_t)mdts;
  if(exponent>=64u)return PROS_NVME_EOVERFLOW;
  v.maximum_transfer_bytes=1ULL<<exponent;
 }
 *out=v;return PROS_NVME_OK;
}
int pros_nvme_validate_namespace(const uint8_t id[4096],struct pros_nvme_namespace*out){
 struct pros_nvme_namespace v; uint64_t sz,cap,use; uint8_t nlbaf,flbas,index,ds; uint16_t ms; uint32_t off;
 if(!id||!out)return PROS_NVME_EINVAL;
 sz=le64(id);cap=le64(id+8);use=le64(id+16);nlbaf=id[25];flbas=id[26];index=(uint8_t)(flbas&15u);
 if(!sz||cap>sz||use>cap||index>nlbaf||index>=16u)return PROS_NVME_EIO;
 off=128u+(uint32_t)index*4u;ms=le16(id+off);ds=id[off+2u];
 /* This slice deliberately admits metadata-free namespaces only. */
 if(ds<9u||ds>16u||ms!=0u||(flbas&0xF0u)||(id[29]&7u))return PROS_NVME_EUNSUPPORTED;
 v.size_lbas=sz;v.capacity_lbas=cap;v.utilization_lbas=use;v.logical_block_size=1u<<ds;
 v.metadata_size=ms;v.lba_format_index=index;v.metadata_extended=(uint8_t)((flbas>>4)&1u);
 v.protection_information=(uint8_t)(id[29]&7u);*out=v;return PROS_NVME_OK;
}
_Static_assert(sizeof(struct pros_nvme_command)==64u,"NVMe command must be 64 bytes");
_Static_assert(sizeof(struct pros_nvme_completion)==16u,"NVMe completion must be 16 bytes");
int pros_nvme_build_identify_command(struct pros_nvme_command*cmd,uint16_t cid,uint32_t nsid,uint8_t cns,uint64_t prp1,uint64_t prp2){
 if(!cmd||cns>3u||prp1==0u||(prp1&4095u)||(prp2&&(prp2&4095u)))return PROS_NVME_EINVAL;
 if((cns==1u&&nsid!=0u)||(cns==0u&&nsid==0u))return PROS_NVME_EINVAL;
 cmd->command_dword0=0x06u|((uint32_t)cid<<16);cmd->namespace_id=nsid;
 cmd->reserved=0u;cmd->metadata_pointer=0u;cmd->data_pointer1=prp1;cmd->data_pointer2=prp2;
 cmd->command_dword10=(uint32_t)cns;cmd->command_dword11=0u;cmd->command_dword12=0u;
 cmd->command_dword13=0u;cmd->command_dword14=0u;cmd->command_dword15=0u;
 return PROS_NVME_OK;
}
int pros_nvme_completion_check(const struct pros_nvme_completion*cqe,uint8_t phase){
 if(!cqe||phase>1u)
  return PROS_NVME_EINVAL;
 if((cqe->status&1u)!=phase)
  return PROS_NVME_EAGAIN;
 return (cqe->status&0xFFFEu)==0u?PROS_NVME_OK:PROS_NVME_EIO;
}
int pros_nvme_plan_prps(uint64_t addr,uint64_t bytes,uint32_t page,struct pros_nvme_prp_plan*out){
 uint64_t off,first,remain,pages;
 if(!out||!bytes||addr>UINT64_MAX-(bytes-1u)||page<4096u||page>PROS_NVME_MAX_PAGE_SIZE||(page&(page-1u)))return PROS_NVME_EINVAL;
 off=addr&(uint64_t)(page-1u);first=(uint64_t)page-off;
 pages=bytes<=first?1u:1u+(bytes-first)/page+(((bytes-first)%page)!=0u);
 if(pages>UINT32_MAX)return PROS_NVME_EOVERFLOW;
 remain=pages;out->first_page_offset=off;out->data_page_count=(uint32_t)pages;
 out->prp_list_entries=remain<=2u?0u:(uint32_t)(remain-1u);out->transfer_bytes=bytes;return PROS_NVME_OK;
}

int pros_nvme_prp_list_page_count(uint32_t data_pages,uint32_t page,
                                  uint32_t *list_pages)
{
 uint64_t entries,capacity,pages;
 if(!list_pages||page<4096u||page>PROS_NVME_MAX_PAGE_SIZE||
    (page&(page-1u)))return PROS_NVME_EINVAL;
 *list_pages=0u;
 if(data_pages<=2u)return PROS_NVME_OK;
 entries=(uint64_t)data_pages-1u;capacity=(uint64_t)page/8u;
 if(capacity<2u)return PROS_NVME_EINVAL;
 pages=(entries-1u)/(capacity-1u)+(((entries-1u)%(capacity-1u))!=0u);
 if(pages>UINT32_MAX)return PROS_NVME_EOVERFLOW;
 *list_pages=(uint32_t)pages;return PROS_NVME_OK;
}
int pros_nvme_build_prp_list(uint64_t data_address,uint32_t data_pages,
                             uint32_t page,uint64_t list_bus,
                             uint64_t *entries,uint32_t capacity,
                             uint32_t *list_pages)
{
 uint32_t pages;uint64_t page_entries,required,first_base,first_data,last_data;
 int rc=pros_nvme_prp_list_page_count(data_pages,page,&pages);
 if(rc!=PROS_NVME_OK||!list_pages)return rc==PROS_NVME_OK?PROS_NVME_EINVAL:rc;
 *list_pages=pages;
 if(data_pages<=2u)return PROS_NVME_OK;
 if(!data_address||!entries||!list_bus||(list_bus&(uint64_t)(page-1u)))
  return PROS_NVME_EINVAL;
 page_entries=(uint64_t)page/8u;required=(uint64_t)pages*page_entries;
 if(required>capacity||required>UINT32_MAX||
    list_bus>UINT64_MAX-(uint64_t)pages*page)
  return PROS_NVME_EOVERFLOW;
 first_base=data_address&~(uint64_t)(page-1u);
 if(first_base>UINT64_MAX-(uint64_t)page)return PROS_NVME_EOVERFLOW;
 first_data=first_base+(uint64_t)page;
 if((uint64_t)(data_pages-2u)>(UINT64_MAX-first_data)/page)
  return PROS_NVME_EOVERFLOW;
 last_data=first_data+(uint64_t)(data_pages-2u)*page;
 if(last_data>UINT64_MAX-(uint64_t)(page-1u))return PROS_NVME_EOVERFLOW;
 for(uint64_t i=0u;i<required;i++)entries[i]=0u;
 {
  uint64_t remaining=(uint64_t)data_pages-1u;
  uint64_t next_data=first_data;
  for(uint32_t p=0u;p<pages;p++){
   uint64_t base=(uint64_t)p*page_entries;
   uint64_t slots=(p+1u<pages)?page_entries-1u:remaining;
   if(slots>remaining||slots>page_entries)return PROS_NVME_EOVERFLOW;
   for(uint64_t j=0u;j<slots;j++){
    entries[base+j]=next_data;
    if(next_data>UINT64_MAX-page)return PROS_NVME_EOVERFLOW;
    next_data+=page;
   }
   remaining-=slots;
   if(p+1u<pages)
    entries[base+page_entries-1u]=list_bus+(uint64_t)(p+1u)*page;
  }
  if(remaining!=0u)return PROS_NVME_EOVERFLOW;
 }
 return PROS_NVME_OK;
}
int pros_nvme_build_io_command(struct pros_nvme_command *cmd,
                               uint16_t cid,uint8_t opcode,uint32_t nsid,
                               uint64_t slba,uint32_t blocks,uint32_t page,
                               uint64_t prp1,uint64_t prp2)
{
 if(!cmd||page<4096u||page>PROS_NVME_MAX_PAGE_SIZE||
    (page&(page-1u)))return PROS_NVME_EINVAL;
 if(opcode==0u){
  if(nsid==0u||blocks!=0u||slba!=0u||prp1!=0u||prp2!=0u)
   return PROS_NVME_EINVAL;
 }else if(opcode==1u||opcode==2u){
  if(nsid==0u||blocks==0u||blocks>65536u||prp1==0u||
     (prp2&&(prp2&(uint64_t)(page-1u))))return PROS_NVME_EINVAL;
 }else return PROS_NVME_EUNSUPPORTED;
 *cmd=(struct pros_nvme_command){0};
 cmd->command_dword0=(uint32_t)opcode|((uint32_t)cid<<16);
 cmd->namespace_id=nsid;cmd->data_pointer1=prp1;cmd->data_pointer2=prp2;
 if(opcode!=0u){
  cmd->command_dword10=(uint32_t)slba;
  cmd->command_dword11=(uint32_t)(slba>>32);
  cmd->command_dword12=(blocks-1u)&0xFFFFu;
 }
 return PROS_NVME_OK;
}
int pros_nvme_register_window_size(uint8_t shift,uint64_t bar_size,uint64_t*out)
{
 uint64_t offset,end,aligned;
 int rc;
 if(!out||bar_size==0u)return PROS_NVME_EINVAL;
 *out=0u;
 rc=pros_nvme_doorbell_offset(1u,1u,shift,&offset);
 if(rc!=PROS_NVME_OK)return rc;
 if(offset>UINT64_MAX-sizeof(uint32_t))return PROS_NVME_EOVERFLOW;
 end=offset+sizeof(uint32_t);
 if(end>bar_size||end>UINT64_MAX-4095u)return PROS_NVME_EOVERFLOW;
 aligned=(end+4095u)&~4095ULL;
 if(aligned>bar_size)return PROS_NVME_EOVERFLOW;
 *out=aligned;
 return PROS_NVME_OK;
}
int pros_nvme_doorbell_offset(uint32_t qid,uint8_t cq,uint8_t shift,uint64_t*out){
 uint64_t index,stride;if(!out||cq>1u||shift>15u)return PROS_NVME_EINVAL;
 index=(uint64_t)qid*2u+(cq?1u:0u);stride=4ULL<<shift;
 if(index>(UINT64_MAX-0x1000u)/stride)return PROS_NVME_EOVERFLOW;
 *out=0x1000u+index*stride;return PROS_NVME_OK;
}
