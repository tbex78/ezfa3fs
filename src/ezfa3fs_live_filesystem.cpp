#include "ezfa3fs/live_filesystem.hpp"
#include "ezfa3fs/mount_status.hpp"
#include "ezfa3fs/packed_block.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <numeric>
#include <set>
#include <sstream>
#include <utility>

namespace ezfa3fs::live {
namespace {
constexpr std::uint16_t major=0;
constexpr std::uint16_t packed_minor=5;
constexpr std::uint16_t packed_direct_boot_minor=6;
constexpr std::uint32_t commit_marker=0xC0FF17EDu;
constexpr std::size_t superblock_header=32;
constexpr std::size_t packed_entry_size=48;

bool matchesRevision(std::uint16_t candidate_major,
                     std::uint16_t candidate_minor,
                     std::uint16_t expected_minor) noexcept {
    return candidate_major==major&&candidate_minor==expected_minor;
}

template<typename T> void put(std::uint8_t* bytes,std::size_t offset,T value) {
    for(std::size_t i=0;i<sizeof(T);++i)bytes[offset+i]=static_cast<std::uint8_t>(value>>(i*8));
}
template<typename T> T get(const std::uint8_t* bytes,std::size_t offset) {
    T value=0;for(std::size_t i=0;i<sizeof(T);++i)value|=static_cast<T>(bytes[offset+i])<<(i*8);return value;
}

bool resolvePackedRecord(
    const Entry& entry,const std::vector<PackedRecord>& records,
    const std::vector<PackedRecordLocation>& locations,
    std::vector<std::uint8_t>& bytes,std::string& error) {

    for(std::size_t index=0;index<records.size();++index) {
        const auto& record=records[index];
        const auto& location=locations[index];
        if(record.id!=entry.packed_record_id||
           location.offset!=entry.packed_record_offset)
            continue;
        if(record.modified_time!=entry.modified_time||
           record.bytes.size()!=entry.size||
           Crc32::calculate(record.bytes.data(),record.bytes.size())!=
               entry.crc32) {
            error="packed record does not match its manifest reference";
            return false;
        }
        bytes=record.bytes;
        error.clear();
        return true;
    }

    error="packed record referenced by the manifest was not found";
    return false;
}

bool validPath(const std::string& path) {
    if(path.empty()||path.front()=='/'||path.find('\\')!=std::string::npos)return false;
    std::size_t begin=0;while(begin<=path.size()) {
        const auto end=path.find('/',begin);const auto part=path.substr(begin,end-begin);
        if(part.empty()||part=="."||part=="..")return false;
        if(end==std::string::npos)break;begin=end+1;
    } return true;
}
std::size_t dataBlockCount(std::uint64_t size) {
    return static_cast<std::size_t>((size+NorFlash::block_size-1)/NorFlash::block_size);
}
bool validDirectBootRomName(const std::string& path) {
    if(!validPath(path)||path.find('/')!=std::string::npos||path.size()<5)return false;
    const auto suffix=path.substr(path.size()-4);
    return std::tolower(static_cast<unsigned char>(suffix[0]))=='.'&&
           std::tolower(static_cast<unsigned char>(suffix[1]))=='g'&&
           std::tolower(static_cast<unsigned char>(suffix[2]))=='b'&&
           std::tolower(static_cast<unsigned char>(suffix[3]))=='a';
}
}

NorFlash::NorFlash(std::size_t blocks)
    :bytes_(blocks<=maximum_image_blocks?blocks*block_size:0,0xFF) {}

bool NorFlash::load(const std::string& path,std::string& error) {
    std::ifstream input(path,std::ios::binary);
    if(!input){error="could not open live image: "+path;return false;}
    std::vector<std::uint8_t> bytes(std::istreambuf_iterator<char>(input),{});
    if(!input.good()&&!input.eof()){error="could not read live image: "+path;return false;}
    if(bytes.size()<3*block_size||bytes.size()/block_size>maximum_image_blocks||bytes.size()%block_size){error="live image must contain 3 to 4,294,967,295 complete 64-KiB blocks";return false;}
    bytes_=std::move(bytes);error.clear();return true;
}

bool NorFlash::load(const std::vector<std::uint8_t>& bytes,std::string& error) {
    if(bytes.size()<3*block_size||bytes.size()/block_size>maximum_image_blocks||bytes.size()%block_size){error="live image must contain 3 to 4,294,967,295 complete 64-KiB blocks";return false;}
    bytes_=bytes;error.clear();return true;
}

bool NorFlash::load(ByteStorage& storage,std::string& error) {
    return load(storage,std::cerr,error);
}

bool NorFlash::load(ByteStorage& storage,std::ostream& progress,std::string& error) {
    if(storage.capacity()!=capacity){error="storage capacity is not 32 MiB";return false;}
    std::vector<std::uint8_t> bytes(capacity);
    progress<<"Reading EZFA3FS cartridge: 0%"<<std::flush;
    for(std::size_t offset=0;offset<capacity;offset+=block_size) {
        if(!storage.read(offset,bytes.data()+offset,block_size,error))return false;
        progress<<"\rReading EZFA3FS cartridge: "<<((offset+block_size)*100/capacity)<<"%"<<std::flush;
    }
    progress<<"\n";
    bytes_=std::move(bytes);error.clear();return true;
}

bool NorFlash::save(const std::string& path,std::string& error) const {
    std::ofstream output(path,std::ios::binary|std::ios::trunc);
    if(!output){error="could not open live image for writing: "+path;return false;}
    output.write(reinterpret_cast<const char*>(bytes_.data()),static_cast<std::streamsize>(bytes_.size()));
    if(!output){error="could not write live image: "+path;return false;}
    error.clear();return true;
}

bool NorFlash::read(std::size_t offset,std::uint8_t* destination,std::size_t size,
                    std::string& error) const {
    if(offset>bytes_.size()||size>bytes_.size()-offset){error="NOR read out of bounds";return false;}
    std::copy_n(bytes_.data()+offset,size,destination);error.clear();return true;
}

bool NorFlash::program(std::size_t offset,const std::uint8_t* source,std::size_t size,
                       std::string& error) {
    if(offset>bytes_.size()||size>bytes_.size()-offset){error="NOR program out of bounds";return false;}
    std::size_t writable=size;
    if(fault_bytes_){writable=std::min(writable,*fault_bytes_);fault_bytes_.reset();}
    for(std::size_t i=0;i<writable;++i) {
        if((bytes_[offset+i]&source[i])!=source[i]){error="NOR program attempted a 0-to-1 transition";return false;}
    }
    for(std::size_t i=0;i<writable;++i)bytes_[offset+i]&=source[i];
    if(writable!=size){error="simulated interrupted NOR program";return false;}
    error.clear();return true;
}

bool BlockDevice::programBlocks(std::size_t first_block,
                                const std::uint8_t* source,
                                std::size_t block_count,
                                std::size_t& completed_blocks,
                                std::string& error) {
    completed_blocks=0;
    for(std::size_t i=0;i<block_count;++i) {
        if(!program((first_block+i)*NorFlash::block_size,
                    source+i*NorFlash::block_size,
                    NorFlash::block_size,error))return false;
        ++completed_blocks;
    }
    error.clear();return true;
}

bool BlockDevice::replaceMetadataBlock(std::size_t block,
                                       const std::uint8_t* source,
                                       std::size_t size,std::string& error) {
    // NOR flash must erase a block before programming it. An overwrite-capable
    // device can be programmed directly, but only when the image covers the
    // whole block -- a partial program would leave stale trailing bytes.
    const bool direct=(
        !requiresErasedBlocks()&&size>=NorFlash::block_size);
    if(!direct&&!eraseBlock(block,error))return false;
    return program(block*NorFlash::block_size,source,size,error);
}

bool BlockDevice::eraseBlocks(const std::vector<std::size_t>& blocks,
                              std::string& error) {
    for(const auto block:blocks)
        if(!eraseBlock(block,error))return false;
    error.clear();return true;
}

bool BlockDevice::replaceBlocks(
    std::size_t first_block,const std::uint8_t* source,
    std::size_t block_count,const std::vector<std::size_t>& erase_blocks,
    std::size_t& completed_blocks,std::string& error) {
    completed_blocks=0;
    if(!erase_blocks.empty()&&
       (!prepareForErase(error)||!eraseBlocks(erase_blocks,error)))return false;
    return prepareForProgram(error)&&
           programBlocks(first_block,source,block_count,completed_blocks,error);
}

bool NorFlash::eraseBlock(std::size_t block,std::string& error) {
    if(block>=this->blockCount()){error="NOR erase block out of bounds";return false;}
    std::fill(bytes_.begin()+static_cast<std::ptrdiff_t>(block*block_size),
              bytes_.begin()+static_cast<std::ptrdiff_t>((block+1)*block_size),0xFF);
    error.clear();return true;
}

bool Filesystem::format(BlockDevice& flash,std::string& error,
                        EraseProgress erase_progress) {
    if(flash.blockCount()<3||flash.blockCount()>NorFlash::maximum_image_blocks){error="filesystem size must contain at least 3 addressable blocks";return false;}
    const std::size_t blocks=flash.blockCount();
    if(erase_progress)erase_progress(0,blocks);
    // Cartridge writer sessions left in read mapping by a >=8 MiB
    // verification read silently drop erase commands, so every erase is
    // gated on a clean session and a dirty one costs a ~4 s restart.
    // Erasing block-by-block interleaves those verification reads with
    // the next erase gate, forcing one restart per block past 8 MiB.
    // Erase the whole device in one batch instead: prepareForErase
    // restarts the writer once, all erase commands then run back-to-back
    // in that single clean session, and readback verification happens
    // afterwards in eraseBlocks.
    std::vector<std::size_t> all_blocks;
    all_blocks.reserve(blocks);
    for(std::size_t block=0;block<blocks;++block)all_blocks.push_back(block);
    if(!flash.prepareForErase(error))return false;
    if(!flash.eraseBlocks(all_blocks,error))return false;
    if(erase_progress)erase_progress(blocks,blocks);
    Filesystem filesystem(flash);
    return filesystem.commit(error);
}

bool Filesystem::formatQuick(BlockDevice& flash,std::string& error) {
    if(flash.blockCount()<3||flash.blockCount()>NorFlash::maximum_image_blocks){error="filesystem size must contain at least 3 addressable blocks";return false;}
    // Quick format: only the superblock slots are invalidated. Data blocks
    // keep their previous contents but the new empty manifest no longer
    // references them, so they count as free space and are overwritten as
    // new files are stored.
    const std::size_t blocks=flash.blockCount();
    for(const std::size_t block:{std::size_t(0),std::size_t(1),blocks-2,blocks-1})
        if(!flash.eraseBlock(block,error))return false;
    Filesystem filesystem(flash);
    return filesystem.commit(error);
}

bool Filesystem::formatDirectBootEmpty(BlockDevice& flash,std::string& error,
                                       std::size_t boot_slot_blocks) {
    if(flash.blockCount()<3||flash.blockCount()>NorFlash::maximum_image_blocks||boot_slot_blocks==0||boot_slot_blocks>flash.blockCount()-2){error="direct-boot size must allow a boot slot plus two metadata blocks (at least 3 blocks total)";return false;}
    for(std::size_t block=0;block<flash.blockCount();++block)
        if(!flash.eraseBlock(block,error))return false;
    Filesystem filesystem(flash);filesystem.layout_=Layout::direct_boot;
    filesystem.boot_slot_blocks_=boot_slot_blocks;
    return filesystem.commit(error);
}

bool Filesystem::formatDirectBoot(BlockDevice& flash,const std::string& rom_name,
                                  const std::vector<std::uint8_t>& rom,
                                  std::uint64_t modified_time,std::string& error) {
    if(!formatDirectBootEmpty(flash,error,dataBlockCount(rom.size())))return false;
    Filesystem filesystem(flash);
    return open(flash,filesystem,error)&&filesystem.putFile(rom_name,rom,modified_time,error);
}

bool Filesystem::open(BlockDevice& flash,Filesystem& result,std::string& error,
                      ScanProgress progress) {
    // Retained for source compatibility. Allocation is now checked lazily at
    // the point of use instead of scanning the complete free tail on mount.
    (void)progress;
    bool found=false;std::uint64_t newest=0;std::size_t chosen=0;
    Layout chosen_layout=Layout::transactional;std::vector<Entry> entries;
    const std::array<std::pair<std::size_t,Layout>,4> candidates{{
        {0,Layout::transactional},{1,Layout::transactional},
        {flash.blockCount()-2,Layout::direct_boot},{flash.blockCount()-1,Layout::direct_boot}}};
    for(const auto& candidate:candidates) {const auto block=candidate.first;const auto layout=candidate.second;
        std::vector<std::uint8_t> bytes(NorFlash::block_size);
        if(!flash.read(block*NorFlash::block_size,bytes.data(),bytes.size(),error))return false;
        const auto candidate_major=get<std::uint16_t>(bytes.data(),8);
        const auto candidate_minor=get<std::uint16_t>(bytes.data(),10);
        const bool current_format=std::equal(format_magic.begin(),format_magic.end(),bytes.begin())&&
            matchesRevision(candidate_major,candidate_minor,packed_minor);
        const bool direct_format=std::equal(direct_boot_format_magic.begin(),direct_boot_format_magic.end(),bytes.begin())&&
            matchesRevision(candidate_major,candidate_minor,
                            packed_direct_boot_minor);
        if((layout==Layout::transactional?!current_format:!direct_format)||get<std::uint32_t>(bytes.data(),28)!=commit_marker)continue;
        const auto length=get<std::uint32_t>(bytes.data(),20);
        if(length>NorFlash::block_size-superblock_header||
           Crc32::calculate(bytes.data()+superblock_header,length)!=get<std::uint32_t>(bytes.data(),24))continue;
        std::vector<Entry> parsed;std::set<std::string> names;
        const bool slotted_direct=layout==Layout::direct_boot;
        const auto entry_size=packed_entry_size;
        const auto slot_blocks=slotted_direct?get<std::uint32_t>(bytes.data()+superblock_header,0):0;
        std::size_t direct_boot_blocks=slotted_direct?slot_blocks:0;
        const auto count=get<std::uint32_t>(bytes.data()+superblock_header,slotted_direct?4:0);std::size_t offset=slotted_direct?8:4;bool valid= !slotted_direct||(slot_blocks>0&&slot_blocks<=flash.blockCount()-2);
        for(std::uint32_t i=0;i<count&&valid;++i) {
            if(offset+entry_size>length){valid=false;break;}
            const auto name_length=get<std::uint16_t>(bytes.data()+superblock_header,offset);
            if(name_length==0||offset+entry_size+name_length>length){valid=false;break;}
            const auto* base=bytes.data()+superblock_header+offset;
            Entry entry;entry.name=std::string(reinterpret_cast<const char*>(base+entry_size),name_length);
            entry.directory=(base[2]&1)!=0;
            entry.storage=(base[2]&2)!=0?StorageType::packed:StorageType::dedicated;
            entry.size=get<std::uint64_t>(base,4);entry.modified_time=get<std::uint64_t>(base,12);
            entry.crc32=get<std::uint32_t>(base,20);entry.first_block=get<std::uint32_t>(base,24);entry.block_count=get<std::uint32_t>(base,28);
            entry.packed_generation=get<std::uint64_t>(base,32);
            entry.packed_record_id=get<std::uint32_t>(base,40);
            entry.packed_record_offset=get<std::uint32_t>(base,44);
            const bool packed_entry=entry.storage==StorageType::packed;
if(!validPath(entry.name)||!names.insert(entry.name).second||
                (base[2]&~3u)!=0||
                (!entry.directory&&!entry.block_count&&entry.size)||
                (entry.directory&&(entry.size||entry.block_count||entry.first_block||entry.crc32))||
                (entry.directory&&packed_entry)||
                (packed_entry&&(entry.block_count!=1||entry.size==0||
                    entry.size>SmallFileAllocationPolicy::threshold||
                    entry.packed_generation==0||entry.packed_record_id==0||
                    entry.packed_record_offset<PackedBlock::header_size||
                    entry.packed_record_offset>=NorFlash::block_size))||
                (!packed_entry&&
                    (entry.packed_generation||entry.packed_record_id||
                     entry.packed_record_offset))||
                (!entry.directory&&(entry.first_block<(layout==Layout::direct_boot?0:2)||
                    static_cast<std::uint64_t>(entry.first_block)+entry.block_count>(layout==Layout::direct_boot?flash.blockCount()-2:flash.blockCount())||
                    entry.size>static_cast<std::uint64_t>(entry.block_count)*NorFlash::block_size))){valid=false;break;}
            if(layout==Layout::direct_boot&&!entry.directory&&
               entry.first_block<direct_boot_blocks) {
                const bool boot_rom=parsed.empty()&&
                    entry.storage==StorageType::dedicated&&
                    entry.first_block==0&&entry.block_count>0&&
                    entry.block_count<=direct_boot_blocks&&
                    validDirectBootRomName(entry.name);
                if(!boot_rom){valid=false;break;}
            }
            parsed.push_back(std::move(entry));offset+=entry_size+name_length;
        }
        if(!valid||offset!=length)continue;
        const auto generation=get<std::uint64_t>(bytes.data(),12);
        if(!found||generation>newest){found=true;newest=generation;chosen=block;
            chosen_layout=layout;
            result.boot_slot_blocks_=slotted_direct?slot_blocks:direct_boot_blocks;
            entries=std::move(parsed);}
        // Ordinary EZFA3FS images retain their two metadata blocks at the
        // beginning of the cartridge.  Avoid tail probes on their hot mount
        // path; direct-boot metadata is consulted only as a fallback.
        if(block==1&&found)break;
    }
    if(!found){error="no valid EZFA3FS superblock found";return false;}
    result.entries_=std::move(entries);result.generation_=newest;
    result.active_superblock_=chosen;result.layout_=chosen_layout;
    // Older empty direct-boot formats reserved 256 blocks before the ROM size
    // was known. Once a ROM exists, its immutable extent is the authoritative
    // partition boundary and any oversized reservation can be released safely.
    if(const auto* rom=result.directBootRom();rom&&rom->block_count>0)
        result.boot_slot_blocks_=rom->block_count;
    result.next_free_block_=result.firstDataBlock();result.unavailable_blocks_.assign(flash.blockCount(),false);
    result.rebuildOccupancy();
    for(const auto& entry:result.entries_)result.next_free_block_=std::max(result.next_free_block_,static_cast<std::size_t>(entry.first_block+entry.block_count));
    error.clear();return true;
}

Entry* Filesystem::find(const std::string& path){auto it=std::find_if(entries_.begin(),entries_.end(),[&](const Entry& e){return e.name==path;});return it==entries_.end()?nullptr:&*it;}
const Entry* Filesystem::find(const std::string& path) const{auto it=std::find_if(entries_.begin(),entries_.end(),[&](const Entry& e){return e.name==path;});return it==entries_.end()?nullptr:&*it;}
const Entry* Filesystem::directBootRom() const noexcept {
    if(!isDirectBoot()||entries_.empty())return nullptr;
    const auto& entry=entries_.front();
    return isDirectBootRom(entry)?&entry:nullptr;
}
bool Filesystem::isDirectBootRom(const Entry& entry) const noexcept {
    return isDirectBoot()&&!entry.directory&&
           entry.storage==StorageType::dedicated&&entry.first_block==0&&
           validDirectBootRomName(entry.name);
}
bool Filesystem::awaitsDirectBootRom() const noexcept {
    return isDirectBoot()&&directBootRom()==nullptr;
}
bool Filesystem::parentExists(const std::string& path) const {
    const auto slash=path.rfind('/');return slash==std::string::npos||
        (find(path.substr(0,slash))&&find(path.substr(0,slash))->directory);
}
std::size_t Filesystem::firstDataBlock() const noexcept { return layout_==Layout::direct_boot?0:2; }
std::size_t Filesystem::allocationStartBlock() const noexcept { return isDirectBoot()?boot_slot_blocks_:firstDataBlock(); }
std::size_t Filesystem::dataEndBlock() const noexcept { return layout_==Layout::direct_boot?flash_.blockCount()-2:flash_.blockCount(); }
std::size_t Filesystem::alternateSuperblock() const noexcept {
    if(layout_==Layout::direct_boot)return active_superblock_==flash_.blockCount()-2?flash_.blockCount()-1:flash_.blockCount()-2;
    return 1-active_superblock_;
}

bool Filesystem::commit(std::string& error) {
    std::vector<std::uint8_t> manifest;manifest.resize(isDirectBoot()?8:4);
    if(isDirectBoot())put<std::uint32_t>(manifest.data(),0,static_cast<std::uint32_t>(boot_slot_blocks_));
    put<std::uint32_t>(manifest.data(),isDirectBoot()?4:0,static_cast<std::uint32_t>(entries_.size()));
    std::set<std::string> names;
    const auto entry_size=packed_entry_size;
    for(const auto& entry:entries_) {
        const bool packed=entry.storage==StorageType::packed;
        const bool invalid_packed=packed&&
            (entry.directory||entry.size==0||
             entry.size>SmallFileAllocationPolicy::threshold||
             entry.block_count!=1||entry.packed_generation==0||
             entry.packed_record_id==0||
             entry.packed_record_offset<PackedBlock::header_size||
             entry.packed_record_offset>=NorFlash::block_size);
        const bool invalid_dedicated=!packed&&
            (entry.packed_generation!=0||entry.packed_record_id!=0||
             entry.packed_record_offset!=0);
        if(!names.insert(entry.name).second||
           entry.name.size()>std::numeric_limits<std::uint16_t>::max()||
           invalid_packed||invalid_dedicated) {
            error="invalid live manifest entry";
            return false;
        }
        const auto offset=manifest.size();manifest.resize(offset+entry_size+entry.name.size(),0);auto* base=manifest.data()+offset;
        put<std::uint16_t>(base,0,static_cast<std::uint16_t>(entry.name.size()));
        base[2]=(entry.directory?1:0)|
            (entry.storage==StorageType::packed?2:0);
        put<std::uint64_t>(base,4,entry.size);put<std::uint64_t>(base,12,entry.modified_time);put<std::uint32_t>(base,20,entry.crc32);
        put<std::uint32_t>(base,24,entry.first_block);put<std::uint32_t>(base,28,entry.block_count);
        put<std::uint64_t>(base,32,entry.packed_generation);
        put<std::uint32_t>(base,40,entry.packed_record_id);
        put<std::uint32_t>(base,44,entry.packed_record_offset);
        std::copy(entry.name.begin(),entry.name.end(),reinterpret_cast<char*>(base+entry_size));
    }
    if(manifest.size()>NorFlash::block_size-superblock_header){error="live manifest exceeds superblock capacity";return false;}
    const auto target=alternateSuperblock();
    std::vector<std::uint8_t> block(NorFlash::block_size,0xFF);const auto& selected_magic=layout_==Layout::direct_boot?direct_boot_format_magic:format_magic;std::copy(selected_magic.begin(),selected_magic.end(),block.begin());
    put<std::uint16_t>(block.data(),8,major);
    put<std::uint16_t>(block.data(),10,
        layout_==Layout::direct_boot?packed_direct_boot_minor:packed_minor);
    put<std::uint64_t>(block.data(),12,generation_+1);
    put<std::uint32_t>(block.data(),20,static_cast<std::uint32_t>(manifest.size()));
    put<std::uint32_t>(block.data(),24,Crc32::calculate(manifest.data(),manifest.size()));put<std::uint32_t>(block.data(),28,commit_marker);
    std::copy(manifest.begin(),manifest.end(),block.begin()+superblock_header);
    if(!flash_.replaceMetadataBlock(target,block.data(),block.size(),error))return false;
    active_superblock_=target;++generation_;
    // Keep the occupancy bitmap in step with the committed manifest so
    // freeBlocks()/blockReferenced() stay correct without any scan.
    rebuildOccupancy();
    error.clear();return true;
}

void Filesystem::rebuildOccupancy() {
    const auto blocks=flash_.blockCount();
    occupancy_.assign((blocks+63)/64,0);
    // The direct-boot slot is reserved space: every block below the ROM size
    // counts as occupied even before the first file commit.
    for(std::size_t block=0;block<boot_slot_blocks_&&block<blocks;++block)
        occupancy_[block>>6]|=std::uint64_t{1}<<(block&63);
    for(const auto& entry:entries_) {
        if(entry.directory)continue;
        const std::size_t end=static_cast<std::size_t>(entry.first_block)+
            entry.block_count;
        for(std::size_t block=entry.first_block;block<end&&block<blocks;++block)
            occupancy_[block>>6]|=std::uint64_t{1}<<(block&63);
    }
}

bool Filesystem::blockReferenced(std::size_t block) const noexcept {
    // Bitmap answer: O(1), no manifest scan. The bitmap is rebuilt at the end
    // of every commit() and on transaction rollback, so it always matches
    // entries_ plus the direct-boot slot reservation.
    if(block>=occupancy_.size()*64)return true;
    return (occupancy_[block>>6]>>(block&63)&1)!=0;
}

std::size_t Filesystem::freeBlocks() const noexcept {
    // The bitmap replaces the old per-block manifest scan. freeBlocks() is on
    // the hot path of every commit (extent allocation precheck and the statfs
    // snapshot), so it must stay O(blocks/64) instead of O(blocks x entries).
    std::size_t count=0;
    for(std::size_t block=firstDataBlock();block<dataEndBlock();++block)
        if(!blockReferenced(block)&&!unavailable_blocks_[block])++count;
    return count;
}

FormatIdentity Filesystem::formatIdentity() const noexcept {
    if(layout_==Layout::direct_boot)
        return {layout_,direct_boot_format_version,true};
    return {layout_,format_version,true};
}

bool Filesystem::inspectSpace(SpaceReport& report,std::string& error,
                              ScanProgress progress) const {
    report={};const auto first_data_block=firstDataBlock();
    const auto total=dataEndBlock()-first_data_block;
    // Overwrite-capable devices (USB disks) reuse unreferenced blocks as-is:
    // there is no erased-versus-programmed distinction to read, so the free
    // space report needs no block I/O at all.
    const bool erased_required=flash_.requiresErasedBlocks();
    std::vector<std::uint8_t> bytes(erased_required?NorFlash::block_size:0);
    std::size_t erased_run=0,post_gc_run=0;
    if(progress)progress(0,total);
    for(std::size_t block=first_data_block;block<dataEndBlock();++block) {
        if(blockReferenced(block)) {
            ++report.active_blocks;erased_run=0;post_gc_run=0;
        } else {
            ++post_gc_run;report.largest_post_gc_extent=std::max(report.largest_post_gc_extent,post_gc_run);
            bool reusable=!erased_required;
            if(erased_required) {
                if(!flash_.read(block*NorFlash::block_size,bytes.data(),bytes.size(),error)) {
                    error="could not inspect live space block "+std::to_string(block)+": "+error;return false;
                }
                const bool blank=std::all_of(bytes.begin(),bytes.end(),[](std::uint8_t byte){return byte==0xFF;});
                if(blank)reusable=true;
                else {++report.reclaimable_blocks;erased_run=0;}
            }
            if(reusable) {
                ++report.erased_blocks;++erased_run;
                report.largest_erased_extent=std::max(report.largest_erased_extent,erased_run);
            }
        }
        if(progress)progress(block-first_data_block+1,total);
    }
    error.clear();return true;
}

Filesystem::ExtentSearchResult Filesystem::findBlankExtent(
    std::size_t block_count,std::size_t& first_block,std::string& error) {
    if(block_count==0){first_block=next_free_block_;error.clear();return ExtentSearchResult::found;}
    if(block_count>freeBlocks()){error.clear();return ExtentSearchResult::no_extent;}
    // On overwrite-capable devices (USB disks) an unreferenced block is free
    // regardless of its content: no blank check, no read, no erase before
    // programming. The NOR-only 0xFF scan below keeps cartridge behaviour.
    const bool erased_required=flash_.requiresErasedBlocks();
    std::vector<std::uint8_t> bytes(erased_required?NorFlash::block_size:0);
    const auto inspect=[&](std::size_t begin,std::size_t end)->bool {
        std::size_t run=0,run_start=begin;
        for(std::size_t block=begin;block<end;++block) {
            if(blockReferenced(block)||unavailable_blocks_[block]){run=0;continue;}

            if(erased_required) {
                if(!flash_.read(block*NorFlash::block_size,bytes.data(),bytes.size(),error)) {
                    error="could not inspect live allocation block "+std::to_string(block)+": "+error;return false;
                }
                const bool blank=std::all_of(
                    bytes.begin(),bytes.end(),
                    [](std::uint8_t byte){return byte==0xFF;});

                // One complete line: a partial line flushed before the
                // read would let concurrent emitters splice into it.
                std::ostringstream inspecting;
                inspecting<<"Inspecting live block "<<block
                           <<" for free space..."
                           <<(blank?" erased.":" occupied.")
                           <<"\n";
                writeDiagnosticLine(std::cerr,inspecting.str());

                if(!blank){unavailable_blocks_[block]=true;run=0;continue;}
            }
            if(run==0)run_start=block;
            if(++run==block_count) {
                first_block=run_start;

                {
                    std::ostringstream text;
                    text<<"Selected free live extent: block "<<first_block;
                    if(block_count>1)
                        text<<'-'<<(first_block+block_count-1);
                    text<<" ("<<block_count<<" block(s)).\n";
                    writeDiagnosticLine(std::cerr,text.str());
                }

                return true;
            }
        }
        return false;
    };
    error.clear();
    const auto start=allocationStartBlock();
    if(inspect(std::max(next_free_block_,start),dataEndBlock())){error.clear();return ExtentSearchResult::found;}
    if(!error.empty())return ExtentSearchResult::error;
    if(next_free_block_>start&&inspect(start,std::min(next_free_block_,dataEndBlock()))){error.clear();return ExtentSearchResult::found;}
    if(!error.empty())return ExtentSearchResult::error;
    error.clear();return ExtentSearchResult::no_extent;
}

bool Filesystem::allocateExtent(std::size_t block_count,std::size_t& first_block,
                                std::string& error,
                                const MaintenanceObserver& maintenance) {
    auto result=findBlankExtent(block_count,first_block,error);
    if(result==ExtentSearchResult::found)return true;
    if(result==ExtentSearchResult::error)return false;

    if(maintenance)maintenance(MaintenanceAction::garbage_collection);
    std::size_t reclaimed=0;
    if(!collectGarbage(reclaimed,error))return false;
    result=findBlankExtent(block_count,first_block,error);
    if(result==ExtentSearchResult::found)return true;
    if(result==ExtentSearchResult::error)return false;
    if(block_count>freeBlocks()) {
        error="live filesystem is out of free blocks";return false;
    }

    if(maintenance)maintenance(MaintenanceAction::compaction);
    CompactionReport report;
    if(!compactFiles(report,error))return false;
    result=findBlankExtent(block_count,first_block,error);
    if(result==ExtentSearchResult::found)return true;
    if(result==ExtentSearchResult::error)return false;
    error="live filesystem is out of free blocks: automatic compaction could not create a contiguous extent";
    return false;
}

bool Filesystem::findBlankExtentBefore(std::size_t limit,
                                       std::size_t block_count,
                                       std::size_t& first_block,
                                       std::string& error) {
    const auto start=allocationStartBlock();
    if(block_count==0||limit<=start||block_count>limit-start){error.clear();return false;}
    // Overwrite-capable devices reuse unreferenced blocks directly; the 0xFF
    // destination scan is a NOR-erase requirement only.
    const bool erased_required=flash_.requiresErasedBlocks();
    std::vector<std::uint8_t> bytes(erased_required?NorFlash::block_size:0);std::size_t run=0,run_start=start;
    error.clear();
    for(std::size_t block=start;block<limit;++block) {
        if(blockReferenced(block)||unavailable_blocks_[block]){run=0;continue;}
        if(erased_required) {
            if(!flash_.read(block*NorFlash::block_size,bytes.data(),bytes.size(),error)) {
                error="could not inspect compaction destination block "+std::to_string(block)+": "+error;return false;
            }
            const bool blank=std::all_of(bytes.begin(),bytes.end(),[](std::uint8_t byte){return byte==0xFF;});
            if(!blank){unavailable_blocks_[block]=true;run=0;continue;}
        }
        if(run==0)run_start=block;
        if(++run==block_count){first_block=run_start;error.clear();return true;}
    }
    error.clear();return false;
}

bool Filesystem::programExtent(std::size_t first_block,
                               const std::vector<std::uint8_t>& bytes,
                               std::string& error) {
    const auto blocks=dataBlockCount(bytes.size());
    std::vector<std::uint8_t> extent(blocks*NorFlash::block_size,0xFF);
    std::copy(bytes.begin(),bytes.end(),extent.begin());
    return programPreparedExtent(first_block,extent,error);
}

bool Filesystem::programPreparedExtent(
    std::size_t first_block,const std::vector<std::uint8_t>& extent,
    std::string& error) {
    const auto blocks=extent.size()/NorFlash::block_size;
    std::size_t completed=0;
    if(!flash_.prepareForProgram(error)||
       !flash_.programBlocks(first_block,extent.data(),blocks,completed,error)) {
        const auto affected=std::min(blocks,completed+1);
        for(std::size_t leaked=0;leaked<affected;++leaked)
            unavailable_blocks_[first_block+leaked]=true;
        next_free_block_=first_block+affected;return false;
    }
    if(completed!=blocks) {
        const auto affected=std::min(blocks,completed+1);
        for(std::size_t leaked=0;leaked<affected;++leaked)
            unavailable_blocks_[first_block+leaked]=true;
        next_free_block_=first_block+affected;
        error="block device reported an incomplete live extent";return false;
    }
    next_free_block_=first_block+blocks;error.clear();return true;
}

bool Filesystem::resizeDirectBootSlot(std::size_t block_count,
                                      std::string& error) {
    if(block_count==0||block_count>dataEndBlock()) {
        error="direct-boot ROM requires "+std::to_string(block_count)+
              " blocks, but only "+std::to_string(dataEndBlock())+
              " blocks are available before metadata";return false;
    }

    if(block_count>boot_slot_blocks_) {
        for(std::size_t block=boot_slot_blocks_;block<block_count;++block) {
            const auto occupied=std::find_if(entries_.begin(),entries_.end(),
                [block](const Entry& entry){
                    return !entry.directory&&block>=entry.first_block&&
                        block<static_cast<std::size_t>(entry.first_block)+entry.block_count;
                });
            if(occupied!=entries_.end()) {
                error="direct-boot ROM requires "+std::to_string(block_count)+
                      " blocks, but its reserved slot has "+
                      std::to_string(boot_slot_blocks_)+" blocks and cannot grow: block "+
                      std::to_string(block)+" is used by "+occupied->name;return false;
            }
        }

        std::vector<std::uint8_t> bytes(NorFlash::block_size);
        for(std::size_t block=boot_slot_blocks_;block<block_count;++block) {
            if(!flash_.read(block*NorFlash::block_size,bytes.data(),bytes.size(),error)) {
                error="could not inspect direct-boot slot expansion block "+
                      std::to_string(block)+": "+error;return false;
            }
            const bool blank=std::all_of(bytes.begin(),bytes.end(),
                [](std::uint8_t byte){return byte==0xFF;});
            if(!blank&&(!flash_.prepareForErase(error)||!flash_.eraseBlock(block,error))) {
                error="could not erase direct-boot slot expansion block "+
                      std::to_string(block)+": "+error;return false;
            }
        }
    }

    boot_slot_blocks_=block_count;
    next_free_block_=std::max(next_free_block_,boot_slot_blocks_);
    error.clear();return true;
}

bool Filesystem::findStaleDirectBootRomBlocks(
    std::size_t block_count,std::vector<std::size_t>& stale_blocks,
    std::string& error) {
    std::vector<std::uint8_t> bytes(NorFlash::block_size);
    stale_blocks.clear();
    for(std::size_t block=0;block<block_count;++block) {
        if(!flash_.read(block*NorFlash::block_size,bytes.data(),bytes.size(),error)) {
            error="could not inspect direct-boot ROM block "+
                  std::to_string(block)+": "+error;return false;
        }
        const bool blank=std::all_of(bytes.begin(),bytes.end(),
            [](std::uint8_t byte){return byte==0xFF;});
        // The capture-proven direct-ROM workflow always erases the split boot
        // sector group before programming offset zero. Keep block zero in the
        // preparation list even when a preceding read reports it blank: that
        // erase sequence is also the hardware transition that makes the
        // following block-zero payload reliable.
        if(block==0||!blank)stale_blocks.push_back(block);
    }
    error.clear();return true;
}

bool Filesystem::canCreateFile(const std::string& path,std::string& error) const {
    if(isDirectBoot()) {
        if(!directBootRom()) {
            if(validDirectBootRomName(path)){error.clear();return true;}
            error="direct-boot EZFA3FS requires its first file to be one root-level .gba ROM";return false;
        }
    }
    if(!validPath(path)||!parentExists(path)||find(path)) {
        error="invalid or existing live file path";return false;
    }
    error.clear();return true;
}

bool Filesystem::createDirectory(const std::string& path,std::string& error) {
    if(isDirectBoot()&&!directBootRom()){error="direct-boot EZFA3FS requires its root .gba ROM before directories";return false;}
    if(!validPath(path)||!parentExists(path)||find(path)){error="invalid or existing live directory path";return false;}
    const auto old=entries_;entries_.push_back({path,0,0,0,0,0,true});
    if(commit(error))return true;entries_=old;rebuildOccupancy();return false;
}

bool Filesystem::putFile(const std::string& path,const std::vector<std::uint8_t>& bytes,
                         std::uint64_t modified_time,std::string& error,
                         MaintenanceObserver maintenance) {
    if(isDirectBoot()) {
        const auto blocks=dataBlockCount(bytes.size());
        if(!directBootRom()) {
            if(!validDirectBootRomName(path)) {
                error="direct-boot EZFA3FS requires its first file to be one root-level .gba ROM";return false;
            }
            if(bytes.empty()) {error="direct-boot EZFA3FS cannot commit an empty boot ROM";return false;}
            const auto previous_entries=entries_;
            const auto previous_boot_slot_blocks=boot_slot_blocks_;
            const auto previous_next_free_block=next_free_block_;
            const auto restore_layout=[&] {
                entries_=previous_entries;
                boot_slot_blocks_=previous_boot_slot_blocks;
                next_free_block_=previous_next_free_block;
                rebuildOccupancy();
            };
            if(!resizeDirectBootSlot(blocks,error))return false;
            // The slot grew; refresh the bitmap before any blockReferenced()
            // query (findStaleDirectBootRomBlocks below reads device state).
            rebuildOccupancy();
            // Removing a boot ROM invalidates only block zero. Its remaining
            // bytes are deliberately reclaimed lazily, so identify every
            // stale block that the replacement will overwrite. Cartridge
            // devices erase and program this extent in one writer session;
            // the in-memory device uses the same operation contract.
            std::vector<std::size_t> stale_blocks;
            if(!findStaleDirectBootRomBlocks(blocks,stale_blocks,error)) {
                restore_layout();return false;
            }
            std::vector<std::uint8_t> extent(blocks*NorFlash::block_size,0xFF);
            std::copy(bytes.begin(),bytes.end(),extent.begin());std::size_t completed=0;
            if(!flash_.replaceBlocks(0,extent.data(),blocks,stale_blocks,
                                     completed,error)||
               completed!=blocks) {
                if(error.empty())error="direct-boot ROM programming was incomplete";
                restore_layout();return false;
            }
            entries_.insert(entries_.begin(),{path,bytes.size(),modified_time,Crc32::calculate(bytes.data(),bytes.size()),0,static_cast<std::uint32_t>(blocks),false});
            next_free_block_=blocks;
            if(commit(error))return true;
            restore_layout();return false;
        }
        if(const auto* existing=find(path);existing&&isDirectBootRom(*existing)) {
            error="the direct-boot ROM at cartridge offset 0 is immutable";return false;
        }
    }
    return putFileViews({FileWriteView{&path,&bytes,modified_time}},
                        error,maintenance);
}

bool Filesystem::putFiles(const std::vector<FileWrite>& files,
                          std::string& error,
                          MaintenanceObserver maintenance) {
    std::vector<FileWriteView> views;
    views.reserve(files.size());
    for(const auto& file:files)
        views.push_back({&file.path,&file.bytes,file.modified_time});
    return putFileViews(views,error,maintenance);
}

bool Filesystem::putFileViews(
    const std::vector<FileWriteView>& files,std::string& error,
    const MaintenanceObserver& maintenance) {
    if(files.empty()) {
        error.clear();
        return true;
    }
    if(isDirectBoot()&&!directBootRom()) {
        error="a batch cannot create the initial direct-boot ROM";
        return false;
    }

    std::set<std::string> batch_names;
    std::vector<const FileWriteView*> packed_writes;
    std::vector<const FileWriteView*> dedicated_writes;
    std::set<std::uint32_t> repack_blocks;
    const SmallFileAllocationPolicy allocation_policy;
    const auto manifest_entry_size=packed_entry_size;
    std::size_t manifest_size=isDirectBoot()?8:4;
    const auto data_capacity=dataEndBlock()-allocationStartBlock();

    for(const auto& entry:entries_)
        manifest_size+=manifest_entry_size+entry.name.size();

    for(const auto& file:files) {
        if(!file.path||!file.bytes||
           !validPath(*file.path)||!parentExists(*file.path)) {
            error="invalid live file path in batch";
            return false;
        }
        if(!batch_names.insert(*file.path).second) {
            error="duplicate live file path in batch: "+*file.path;
            return false;
        }
        const auto* existing=find(*file.path);
        if(existing&&existing->directory) {
            error="live path is a directory: "+*file.path;
            return false;
        }
        if(existing&&isDirectBootRom(*existing)) {
            error="the direct-boot ROM at cartridge offset 0 is immutable";
            return false;
        }
        if(!existing)
            manifest_size+=manifest_entry_size+file.path->size();
        if(file.path->size()>std::numeric_limits<std::uint16_t>::max()||
           manifest_size>NorFlash::block_size-superblock_header) {
            error="live manifest exceeds superblock capacity";
            return false;
        }

        if(existing&&existing->storage==StorageType::packed)
            repack_blocks.insert(existing->first_block);

        if(allocation_policy.shouldPack(file.bytes->size()))
            packed_writes.push_back(&file);
        else
            dedicated_writes.push_back(&file);
    }

    // New small files opportunistically share the fullest existing block that
    // can accept at least one incoming record. Do not copy a full block forward
    // merely to allocate an additional block beside it.
    if(!packed_writes.empty()&&repack_blocks.empty()) {
        const auto smallest_incoming=std::min_element(
            packed_writes.begin(),packed_writes.end(),
            [](const FileWriteView* left,const FileWriteView* right) {
                return left->bytes->size()<right->bytes->size();
            });
        const auto incoming_size=PackedBlock::encodedRecordSize(
            (*smallest_incoming)->bytes->size());
        std::vector<std::pair<std::uint32_t,std::size_t>> live_lengths;
        for(const auto& entry:entries_) {
            if(entry.storage!=StorageType::packed)continue;
            const auto existing=std::find_if(
                live_lengths.begin(),live_lengths.end(),
                [&entry](const auto& candidate) {
                    return candidate.first==entry.first_block;
                });
            if(existing==live_lengths.end())
                live_lengths.push_back({
                    entry.first_block,
                    PackedBlock::header_size+
                        PackedBlock::encodedRecordSize(entry.size)
                });
            else
                existing->second+=PackedBlock::encodedRecordSize(entry.size);
        }

        std::uint32_t candidate_block=0;
        std::size_t candidate_used=0;
        for(const auto& candidate:live_lengths) {
            if(candidate.second<=PackedBlock::block_size&&
               incoming_size<=PackedBlock::block_size-candidate.second&&
               candidate.second>candidate_used) {
                candidate_block=candidate.first;
                candidate_used=candidate.second;
            }
        }
        if(candidate_used!=0)repack_blocks.insert(candidate_block);
    }

    struct PendingPackedRecord final {
        std::string path;
        PackedRecord record;
        std::uint32_t crc32 = 0;
    };
    std::vector<PendingPackedRecord> packed_records;
    std::uint64_t next_record_id=1;
    std::uint64_t next_packed_generation=1;
    for(const auto& entry:entries_) {
        if(entry.storage!=StorageType::packed)
            continue;
        next_record_id=std::max(
            next_record_id,
            static_cast<std::uint64_t>(entry.packed_record_id)+1);
        if(entry.packed_generation==std::numeric_limits<std::uint64_t>::max()) {
            error="packed block generation space is exhausted";
            return false;
        }
        next_packed_generation=std::max(
            next_packed_generation,entry.packed_generation+1);
    }

    for(const auto block:repack_blocks) {
        std::vector<const Entry*> carried_entries;
        for(const auto& entry:entries_)
            if(entry.storage==StorageType::packed&&
               entry.first_block==block&&
               batch_names.count(entry.name)==0)
                carried_entries.push_back(&entry);
        if(carried_entries.empty())continue;

        std::vector<PackedRecord> records;
        std::vector<PackedRecordLocation> locations;
        if(!readPackedBlock(
                block,carried_entries.front()->packed_generation,
                records,locations,error))
            return false;

        for(const auto* entry:carried_entries) {
            if(entry->packed_generation!=
               carried_entries.front()->packed_generation) {
                error="manifest contains inconsistent packed-block generations";
                return false;
            }
            std::vector<std::uint8_t> bytes;
            if(!resolvePackedRecord(
                    *entry,records,locations,bytes,error))
                return false;
            packed_records.push_back({
                entry->name,
                {entry->packed_record_id,entry->modified_time,
                 std::move(bytes)},
                entry->crc32
            });
        }
    }

    for(const auto* file:packed_writes) {
        if(next_record_id>std::numeric_limits<std::uint32_t>::max()) {
            error="packed record identifier space is exhausted";
            return false;
        }
        packed_records.push_back({
            *file->path,
            {static_cast<std::uint32_t>(next_record_id++),
             file->modified_time,*file->bytes},
            Crc32::calculate(file->bytes->data(),file->bytes->size())
        });
    }

    // Pack in canonical first-fit-decreasing order instead of arrival order,
    // so a batch occupies the same blocks no matter which order the caller
    // offered the files in. `packed_bins` indexes into `packed_records`, and
    // every downstream consumer (bin planning, entry replacement) goes
    // through those indices, so reordering here is transparent.
    std::vector<PackedRecord> records_to_allocate;
    records_to_allocate.reserve(packed_records.size());
    for(const auto& pending:packed_records)
        records_to_allocate.push_back(pending.record);
    const auto pack_order=
        PackedBlockAllocator::firstFitDecreasingOrder(records_to_allocate);
    std::vector<PackedRecord> packed_in_order;
    packed_in_order.reserve(records_to_allocate.size());
    for(const auto index:pack_order)
        packed_in_order.push_back(std::move(records_to_allocate[index]));
    std::vector<PackedBlockAllocator::Bin> packed_bins;
    if(!PackedBlockAllocator::buildPlan(
            packed_in_order,packed_bins,error))
        return false;

    // Map sorted (allocator) positions back onto the original packed_records
    // so entry replacement keeps the correct path, bytes, and CRC per record.
    std::vector<std::size_t> pack_index_map;
    pack_index_map.reserve(pack_order.size());
    for(const auto original_index:pack_order)
        pack_index_map.push_back(original_index);

    std::size_t dedicated_blocks=0;
    for(const auto* file:dedicated_writes) {
        const auto blocks=dataBlockCount(file->bytes->size());
        if(dedicated_blocks>data_capacity||
           blocks>data_capacity-dedicated_blocks) {
            error="live filesystem batch is out of free blocks";
            return false;
        }
        dedicated_blocks+=blocks;
    }
    if(packed_bins.size()>data_capacity-dedicated_blocks) {
        error="live filesystem batch is out of free blocks";
        return false;
    }
    const auto total_blocks=packed_bins.size()+dedicated_blocks;

    // The block numbers are only final once allocateExtent() picks the
    // destination extent, so the summary is reported after programming.
    std::size_t first_block=next_free_block_;
    std::vector<std::vector<PackedRecordLocation>> packed_locations;
    std::string block_ranges;
    if(total_blocks) {
        std::vector<std::uint8_t> extent(
            total_blocks*NorFlash::block_size,0xFF);
        packed_locations.reserve(packed_bins.size());
        for(std::size_t bin_index=0;bin_index<packed_bins.size();++bin_index) {
            std::vector<PackedRecord> records;
            for(const auto packed_index:packed_bins[bin_index])
                records.push_back(packed_in_order[packed_index]);
            std::vector<std::uint8_t> packed_block;
            std::vector<PackedRecordLocation> locations;
            if(!PackedBlock::encode(
                    next_packed_generation,records,packed_block,locations,error))
                return false;
            std::copy(
                packed_block.begin(),packed_block.end(),
                extent.begin()+static_cast<std::ptrdiff_t>(
                    bin_index*NorFlash::block_size));
            packed_locations.push_back(std::move(locations));
        }

        std::size_t destination_block=packed_bins.size();
        for(const auto* file:dedicated_writes) {
            std::copy(file->bytes->begin(),file->bytes->end(),
                      extent.begin()+static_cast<std::ptrdiff_t>(
                          destination_block*NorFlash::block_size));
            destination_block+=dataBlockCount(file->bytes->size());
        }

        constexpr unsigned extent_attempts=3;
        std::string program_error;
        bool programmed=false;
        for(unsigned attempt=1;attempt<=extent_attempts;++attempt) {
            if(!allocateExtent(total_blocks,first_block,error,maintenance)) {
                if(!program_error.empty())
                    error=program_error+"; alternate extent unavailable: "+error;
                return false;
            }
            next_free_block_=first_block;
            if(programPreparedExtent(first_block,extent,error)) {
                programmed=true;
                break;
            }
            program_error=error;
        }
        if(!programmed) {
            error=program_error;
            return false;
        }

        // Block numbers, in extent layout order: the packed bins first,
        // then one dedicated range per large file. A bin holding records
        // carried over from an existing packed block is a repack: NOR
        // cannot update in place, so the combined payload is rewritten
        // into a fresh block.
        std::ostringstream ranges;
        ranges<<"";
        for(std::size_t bin_index=0;bin_index<packed_bins.size();++bin_index) {
            const auto bin_block=first_block+bin_index;
            std::size_t carried_records=0;
            std::vector<std::uint32_t> source_blocks;
            for(const auto packed_index:packed_bins[bin_index]) {
                const auto& pending=packed_records[
                    pack_index_map.at(packed_index)];
                const auto* origin=find(pending.path);
                if(origin&&origin->storage==StorageType::packed&&
                   origin->first_block!=bin_block) {
                    ++carried_records;
                    source_blocks.push_back(origin->first_block);
                }
            }
            if(bin_index==0)ranges<<' ';
            else ranges<<", ";
            if(carried_records!=0) {
                std::sort(source_blocks.begin(),source_blocks.end());
                source_blocks.erase(
                    std::unique(source_blocks.begin(),source_blocks.end()),
                    source_blocks.end());
                ranges<<"Repacked "<<carried_records
                      <<" record(s) from block";
                if(source_blocks.size()!=1)ranges<<'s';
                for(std::size_t i=0;i<source_blocks.size();++i) {
                    if(i!=0)ranges<<',';
                    ranges<<' '<<source_blocks[i];
                }
                ranges<<" into block "<<bin_block;
            } else
                ranges<<"Packed at block "<<bin_block;
        }
        std::size_t block=first_block+packed_bins.size();
        for(const auto* file:dedicated_writes) {
            const auto blocks=dataBlockCount(file->bytes->size());
            ranges<<" Dedicated block(s) "<<block;
            if(block+blocks-1!=block)ranges<<'-'<<(block+blocks-1);
            ranges<<'/'<<file->path;
            block+=blocks;
        }
        block_ranges=ranges.str();
    }

    {
        std::ostringstream put_files;
        put_files<<"Filesystem putFiles: "<<files.size()<<" file(s), "
                 <<total_blocks<<" block(s), "<<packed_bins.size()
                 <<" packed block(s)."<<block_ranges;
        if(!block_ranges.empty()||total_blocks)put_files<<'\n';
        writeDiagnosticLine(std::cerr,put_files.str());
    }

    const auto old=entries_;
    for(std::size_t bin_index=0;bin_index<packed_bins.size();++bin_index) {
        for(std::size_t location_index=0;
            location_index<packed_bins[bin_index].size();++location_index) {
            const auto& pending=packed_records[
                pack_index_map.at(packed_bins[bin_index][location_index])];
            const auto& location=packed_locations[bin_index][location_index];
            Entry replacement{
                pending.path,
                pending.record.bytes.size(),
                pending.record.modified_time,
                pending.crc32,
                static_cast<std::uint32_t>(first_block+bin_index),
                1,
                false,
                StorageType::packed,
                next_packed_generation,
                location.id,
                location.offset
            };
            if(auto* existing=find(pending.path))
                *existing=std::move(replacement);
            else
                entries_.push_back(std::move(replacement));
        }
    }

    std::size_t block_offset=packed_bins.size();
    for(const auto* file:dedicated_writes) {
        const auto blocks=dataBlockCount(file->bytes->size());
        Entry replacement{
            *file->path,
            file->bytes->size(),
            file->modified_time,
            Crc32::calculate(file->bytes->data(),file->bytes->size()),
            static_cast<std::uint32_t>(first_block+block_offset),
            static_cast<std::uint32_t>(blocks),
            false
        };
        if(auto* existing=find(*file->path))
            *existing=std::move(replacement);
        else
            entries_.push_back(std::move(replacement));
        block_offset+=blocks;
    }

    if(commit(error))
        return true;
    entries_=old;
    rebuildOccupancy();
    return false;
}

bool Filesystem::removeEmptyFiles(
    std::size_t& removed_files,
    std::string& error) {

    removed_files=0;

    const auto old_entries=entries_;
    const auto old_next_free_block=next_free_block_;

    for(auto it=entries_.begin();it!=entries_.end();) {
        if(it->directory||
           it->size!=0||
           isDirectBootRom(*it)) {
            ++it;
            continue;
        }

        {
            std::ostringstream removing;
            removing<<"Removing stale zero-byte file: "<<it->name;
            if(it->block_count) {
                removing<<" (releasing block "<<it->first_block;
                if(it->block_count>1)
                    removing<<'-'
                            <<(static_cast<std::size_t>(it->first_block)+
                               it->block_count-1);
                removing<<')';
            }
            removing<<".\n";
            writeDiagnosticLine(std::cerr,removing.str());
        }

        it=entries_.erase(it);
        ++removed_files;
    }

    if(removed_files==0) {
        error.clear();
        return true;
    }

    // This is mount-startup cleanup, so there is no useful hot allocation
    // cursor to preserve. Recompute it without any stale empty-file extents.
    next_free_block_=allocationStartBlock();

    for(const auto& entry:entries_) {
        if(entry.directory)
            continue;

        next_free_block_=std::max(
            next_free_block_,
            static_cast<std::size_t>(
                entry.first_block+entry.block_count));
    }

    // Publish the manifest without the empty entries before GC is allowed to
    // erase any physical blocks they may previously have occupied.
    if(commit(error)) {
        error.clear();
        return true;
    }

    entries_=old_entries;
    next_free_block_=old_next_free_block;
    rebuildOccupancy();

    error=
        "could not remove stale zero-byte files: "+error;
    return false;
}


bool Filesystem::collectGarbageStep(
    GarbageCollectionState& state,
    bool resynchronize_metadata,
    bool& complete,
    std::string& error) {

    const auto first_data_block=firstDataBlock();
    const auto end_block=dataEndBlock();

    complete=false;
    state.last_reclaimed_blocks.clear();

    // Overwrite-capable devices (USB disks) have no garbage: unreferenced
    // blocks are immediately reusable, so idle collection is a no-op.
    if(!flash_.requiresErasedBlocks()) {
        state.reclaimed_blocks=0;
        state.pending_blocks.clear();
        complete=true;
        error.clear();
        return true;
    }

    if(!state.initialized) {
        state.next_block=first_data_block;
        state.reclaimed_blocks=0;
        state.pending_blocks.clear();
        state.last_reclaimed_blocks.clear();
        state.metadata_synchronized=false;
        state.initialized=true;
    }

    if(resynchronize_metadata) {
        state.metadata_synchronized=false;

        // The manifest may have changed while GC was paused. Previously live
        // blocks anywhere behind the cursor may now be garbage, and queued
        // candidates may have become live. Discard every stale decision and
        // rescan the complete data range against the new manifest.
        state.next_block=first_data_block;
        state.pending_blocks.clear();
    }

    // Scan at most one block per cooperative maintenance step. Cartridge-facing
    // requests can therefore interrupt the scan promptly, while metadata-only
    // FUSE traffic continues independently without resetting this pass.
    if(state.next_block<end_block) {
        const auto block=state.next_block++;

        if(!blockReferenced(block)) {
            std::vector<std::uint8_t> bytes(NorFlash::block_size);

            if(!flash_.read(
                    block*NorFlash::block_size,
                    bytes.data(),bytes.size(),error)) {
                error=
                    "could not inspect idle garbage block "+
                    std::to_string(block)+": "+error;
                return false;
            }

            const bool blank=std::all_of(
                bytes.begin(),bytes.end(),
                [](std::uint8_t byte){return byte==0xFF;});

            if(blank) {
                unavailable_blocks_[block]=false;
            } else {
                state.pending_blocks.push_back(block);
            }
        }

        // Always return after inspection, including the final block. This gives
        // the mount scheduler one last opportunity to observe a waiting
        // cartridge request before the accumulated erase batch begins.
        error.clear();
        return true;
    }

    if(!state.pending_blocks.empty()) {
        // Before the first destructive batch -- and again after any foreground
        // mutation -- publish an identical current manifest generation. Both
        // durable generations then agree that these stale blocks are garbage.
        if(!state.metadata_synchronized) {
            if(!commit(error)) {
                error=
                    "could not synchronize metadata before idle garbage "
                    "collection: "+error;
                return false;
            }

            state.metadata_synchronized=true;
        }

        // Inspection leaves the cartridge in its read mapping. Transition to
        // the writer exactly once for the entire batch.
        if(!flash_.prepareForErase(error)) {
            error=
                "could not prepare idle garbage erase batch: "+error;
            return false;
        }

        // Reclaim the complete pass in one maximal batch. The mount keeps
        // metadata-only operations independent from this cartridge transaction,
        // avoiding one writer restart and readback transition per stale block.
        const auto batch=state.pending_blocks;

        for(const auto block:batch)
            unavailable_blocks_[block]=true;

        if(!flash_.eraseBlocks(batch,error)) {
            // Leave these blocks unavailable after an uncertain partial batch.
            // A later maintenance pass may inspect/reclaim them safely.
            error=
                "could not erase idle garbage batch: "+error;
            return false;
        }

        for(const auto block:batch)
            unavailable_blocks_[block]=false;

        state.reclaimed_blocks+=batch.size();
        state.last_reclaimed_blocks=batch;
        state.pending_blocks.clear();
    }

    complete=true;

    error.clear();
    return true;
}


bool Filesystem::collectGarbage(
    std::size_t& reclaimed_blocks,
    std::string& error,
    ScanProgress progress) {

    reclaimed_blocks=0;

    const auto first_data_block=firstDataBlock();
    const auto end_block=dataEndBlock();
    const auto total=end_block-first_data_block;

    // Overwrite-capable devices (USB disks) can reuse unreferenced blocks
    // directly, so programmed-but-unreferenced blocks are not garbage:
    // there is nothing to reclaim and no reason to write 0xFF over a disk.
    if(!flash_.requiresErasedBlocks()) {
        if(progress)progress(0,total);
        if(progress)progress(total,total);
        error.clear();
        return true;
    }

    std::vector<std::uint8_t> bytes(NorFlash::block_size);
    std::vector<std::size_t> garbage;

    if(progress)
        progress(0,total);

    for(std::size_t block=first_data_block;
        block<end_block;
        ++block) {

        if(!blockReferenced(block)) {
            if(!flash_.read(
                    block*NorFlash::block_size,
                    bytes.data(),bytes.size(),error)) {
                error=
                    "could not inspect garbage-collection block "+
                    std::to_string(block)+": "+error;
                return false;
            }

            const bool blank=std::all_of(
                bytes.begin(),bytes.end(),
                [](std::uint8_t byte){return byte==0xFF;});

            if(blank)
                unavailable_blocks_[block]=false;
            else
                garbage.push_back(block);
        }

        if(progress)
            progress(block-first_data_block+1,total);
    }

    if(garbage.empty()) {
        error.clear();
        return true;
    }

    // Publish the same current manifest to the alternate superblock before
    // reclaiming anything. Both durable generations therefore agree that the
    // complete batch below is unreferenced.
    if(!commit(error)) {
        error=
            "could not synchronize live metadata before garbage collection: "+
            error;
        return false;
    }

    // The allocation scan left the cartridge in read mode. Restart the writer
    // ONCE, then send every stale logical block through the cartridge's batch
    // erase implementation. Previously prepareForErase() was called once per
    // block, causing a multi-second writer restart for every 64-KiB block.
    if(!flash_.prepareForErase(error)) {
        error=
            "could not prepare cartridge for garbage-collection batch: "+
            error;
        return false;
    }

    for(const auto block:garbage)
        unavailable_blocks_[block]=true;

    if(!flash_.eraseBlocks(garbage,error)) {
        // Keep every candidate unavailable after an uncertain partial batch.
        error=
            "could not reclaim live garbage batch: "+error;
        return false;
    }

    for(const auto block:garbage)
        unavailable_blocks_[block]=false;

    reclaimed_blocks=garbage.size();

    // Do not reset next_free_block_. Keeping the hot allocation cursor avoids
    // another scan from the beginning of the cartridge after collection.
    error.clear();
    return true;
}


bool Filesystem::compact(CompactionReport& report,std::string& error,
                         ScanProgress progress,bool rebuild) {
    report={};
    // The rebuild path is user-invoked only: it rewrites every file once and
    // peaks at roughly the total file size in RAM. Automatic callers
    // (allocateExtent, idle GC) use compactFiles and never get here.
    if(rebuild) {
        // A rebuild rewrites the whole device, so it always reclaims
        // programmed-but-unreferenced blocks even when the packed layout
        // cannot shrink. Run the garbage scan first so its blocks are
        // reclaimed instead of hidden behind the "already optimal" skip.
        if(!collectGarbage(report.garbage_blocks_reclaimed,error,progress))
            return false;
        bool improved=false;
        if(!rebuildSorted(report,improved,error))return false;
        error.clear();
        return true;
    }
    if(!collectGarbage(report.garbage_blocks_reclaimed,error,progress))return false;
    return compactFiles(report,error);
}

bool Filesystem::compactPackedBlocks(
    CompactionReport& report,std::string& error) {

    std::set<std::uint32_t> source_block_set;
    std::vector<std::size_t> entry_indexes;
    std::vector<PackedRecord> records;
    std::uint64_t packed_generation=1;

    for(const auto& entry:entries_)
        if(entry.storage==StorageType::packed)
            source_block_set.insert(entry.first_block);

    for(const auto block:source_block_set) {
        const auto first=std::find_if(
            entries_.begin(),entries_.end(),
            [block](const Entry& entry) {
                return entry.storage==StorageType::packed&&
                       entry.first_block==block;
            });
        if(first==entries_.end())continue;
        if(first->packed_generation==std::numeric_limits<std::uint64_t>::max()) {
            error="packed block generation space is exhausted";
            return false;
        }

        std::vector<PackedRecord> block_records;
        std::vector<PackedRecordLocation> block_locations;
        if(!readPackedBlock(
                block,first->packed_generation,
                block_records,block_locations,error))
            return false;

        for(std::size_t index=0;index<entries_.size();++index) {
            const auto& entry=entries_[index];
            if(entry.storage!=StorageType::packed||
               entry.first_block!=block)
                continue;
            if(entry.packed_generation!=first->packed_generation) {
                error="manifest contains inconsistent packed-block generations";
                return false;
            }
            if(entry_indexes.size()>=
               std::numeric_limits<std::uint32_t>::max()) {
                error="packed record identifier space is exhausted";
                return false;
            }

            std::vector<std::uint8_t> bytes;
            if(!resolvePackedRecord(
                    entry,block_records,block_locations,bytes,error))
                return false;
            entry_indexes.push_back(index);
            records.push_back({
                static_cast<std::uint32_t>(entry_indexes.size()),
                entry.modified_time,
                std::move(bytes)
            });
        }
        packed_generation=std::max(
            packed_generation,first->packed_generation+1);
    }

    if(records.empty()) {
        error.clear();
        return true;
    }

    // Offer records to the allocator in descending encoded size
    // (first-fit-decreasing) via the shared canonical packing order.
    const auto order=
        PackedBlockAllocator::firstFitDecreasingOrder(records);
    std::vector<PackedRecord> sorted_records;
    std::vector<std::size_t> sorted_entry_indexes;
    sorted_records.reserve(records.size());
    sorted_entry_indexes.reserve(entry_indexes.size());
    for(const auto index:order) {
        sorted_records.push_back(std::move(records[index]));
        sorted_entry_indexes.push_back(entry_indexes[index]);
    }

    std::vector<PackedBlockAllocator::Bin> bins;
    if(!PackedBlockAllocator::buildPlan(sorted_records,bins,error))return false;

    const auto current_blocks=source_block_set.size();
    // Repacking is strictly improving: never rewrite packed blocks for zero or
    // negative gain (NOR wear + write amplification).
    if(bins.size()>=current_blocks) {
        error.clear();
        return true;
    }

    std::size_t destination=0;
    const auto search=findBlankExtent(bins.size(),destination,error);
    if(search==ExtentSearchResult::error)return false;
    if(search==ExtentSearchResult::no_extent) {
        // Packed compaction is opportunistic. Dedicated-extent compaction
        // can still make progress without a copy-on-write destination.
        // The skip stays visible: an improving plan that cannot be placed
        // is actionable (retry with --rebuild), never silence.
        report.packed_repack_skipped_blocks=bins.size();
        error.clear();
        return true;
    }

    std::vector<std::uint8_t> extent(
        bins.size()*NorFlash::block_size,0xFF);
    std::vector<std::vector<PackedRecordLocation>> locations;
    locations.reserve(bins.size());
    for(std::size_t bin_index=0;bin_index<bins.size();++bin_index) {
        std::vector<PackedRecord> block_records;
        block_records.reserve(bins[bin_index].size());
        for(const auto record_index:bins[bin_index])
            block_records.push_back(sorted_records[record_index]);

        std::vector<std::uint8_t> block;
        std::vector<PackedRecordLocation> block_locations;
        if(!PackedBlock::encode(
                packed_generation,block_records,block,block_locations,error))
            return false;
        std::copy(
            block.begin(),block.end(),
            extent.begin()+static_cast<std::ptrdiff_t>(
                bin_index*NorFlash::block_size));
        locations.push_back(std::move(block_locations));
    }

    if(!programPreparedExtent(destination,extent,error))return false;

    const auto old_entries=entries_;
    for(std::size_t bin_index=0;bin_index<bins.size();++bin_index) {
        for(std::size_t location_index=0;
            location_index<bins[bin_index].size();++location_index) {
            const auto record_index=bins[bin_index][location_index];
            auto& entry=entries_[sorted_entry_indexes[record_index]];
            entry.first_block=static_cast<std::uint32_t>(
                destination+bin_index);
            entry.block_count=1;
            entry.packed_generation=packed_generation;
            entry.packed_record_id=locations[bin_index][location_index].id;
            entry.packed_record_offset=
                locations[bin_index][location_index].offset;
        }
    }

    if(!commit(error)) {
        entries_=old_entries;
        rebuildOccupancy();
        for(std::size_t block=0;block<bins.size();++block)
            unavailable_blocks_[destination+block]=true;
        error="could not commit compacted packed blocks: "+error;
        return false;
    }
    if(!commit(error)) {
        error="could not synchronize compacted packed metadata: "+error;
        return false;
    }

    std::vector<std::size_t> source_blocks(
        source_block_set.begin(),source_block_set.end());
    // Overwrite-capable devices reuse the vacated source blocks directly once
    // the manifest no longer references them; only NOR needs the erase pass.
    if(flash_.requiresErasedBlocks()) {
        if(!flash_.prepareForErase(error)) {
            error="could not prepare compacted packed source blocks for erase: "+
                  error;
            return false;
        }
        for(const auto block:source_blocks)
            unavailable_blocks_[block]=true;
        if(!flash_.eraseBlocks(source_blocks,error)) {
            error="could not erase compacted packed source blocks: "+error;
            return false;
        }
        for(const auto block:source_blocks)
            unavailable_blocks_[block]=false;
    }

    report.files_relocated+=sorted_records.size();
    report.blocks_relocated+=source_blocks.size();
    report.packed_blocks_reclaimed+=current_blocks-bins.size();
    next_free_block_=allocationStartBlock();
    error.clear();
    return true;
}

// Cheap pre-check for the full rebuild, from the manifest alone (no file
// reads, no device writes): predict the block count a fresh re-import would
// occupy and compare it with current occupancy. The prediction mirrors the
// write path exactly -- small files are re-planned first-fit-decreasing over
// their encoded sizes, every dedicated file still costs one block per 64
// KiB, and the direct-boot ROM keeps its boot slot -- so "no simulated
// improvement" means the rebuild would pay full read/write cost and a NOR
// wear cycle for zero gain. In that case the report is marked
// rebuild_already_optimal and the device is left untouched.
bool Filesystem::rebuildWouldNotImprove(CompactionReport& report,
                                        std::string& error) {
    std::set<std::size_t> occupied;
    std::vector<std::size_t> encoded_sizes;
    std::size_t dedicated_blocks=0;
    for(const auto& entry:entries_) {
        if(entry.directory)continue;
        // The direct-boot ROM is re-written first through putFile and keeps
        // its boot slot; account for it once, below.
        if(isDirectBootRom(entry))continue;
        for(std::size_t block=0;block<entry.block_count;++block)
            occupied.insert(
                static_cast<std::size_t>(entry.first_block)+block);
        // Mirror putFileViews' split: the allocation policy decides by
        // size, not by the entry's current storage.
        if(entry.size>SmallFileAllocationPolicy::threshold)
            dedicated_blocks+=dataBlockCount(entry.size);
        else if(entry.size>0)
            encoded_sizes.push_back(
                PackedBlock::encodedRecordSize(entry.size));
    }

    // First-fit-decreasing over encoded sizes, the same policy
    // PackedBlockAllocator::buildPlan applies to a batch. Ties are
    // interchangeable: equal encoded sizes pack identically in any order.
    std::sort(encoded_sizes.begin(),encoded_sizes.end(),
              [](std::size_t left,std::size_t right){return left>right;});
    std::vector<std::size_t> used;
    for(const auto encoded:encoded_sizes) {
        bool placed=false;
        for(auto& length:used) {
            if(encoded<=NorFlash::block_size-length) {
                length+=encoded;
                placed=true;
                break;
            }
        }
        if(!placed)used.push_back(PackedBlock::header_size+encoded);
    }

    std::size_t predicted=used.size()+dedicated_blocks;
    if(isDirectBoot())predicted+=boot_slot_blocks_;
    if(predicted<occupied.size())return false;

    report.rebuild_already_optimal=true;
    error.clear();
    return true;
}

// Full rebuild: read every file into memory, format a blank filesystem over
// the same device, and re-import all files in one batch sorted by descending
// size. Read-everything-first/format-last makes "never leave the device
// blank" true by construction for any read failure; the only destructive
// failure mode is a commit failure after the erase, which is surfaced
// explicitly (the data was in RAM; compact --rebuild can be retried).
bool Filesystem::rebuildSorted(
    CompactionReport& report,bool& improved,std::string& error) {
    improved=false;

    // Pre-check before any formatting or file reads: a rebuild that cannot
    // improve the block count leaves the device untouched.
    if(rebuildWouldNotImprove(report,error))return true;

    struct SnapshotFile { Entry entry; std::vector<std::uint8_t> bytes; };
    std::vector<SnapshotFile> snapshot;
    std::vector<std::string> directories;
    std::set<std::size_t> occupied_before;
    for(const auto& entry:entries_) {
        if(entry.directory) { directories.push_back(entry.name); continue; }
        std::vector<std::uint8_t> bytes;
        // Any read failure aborts here, before the device is touched.
        if(!readFile(entry.name,bytes,error))return false;
        for(std::size_t block=0;block<entry.block_count;++block)
            occupied_before.insert(static_cast<std::size_t>(entry.first_block)+block);
        snapshot.push_back({entry,std::move(bytes)});
    }
    if(snapshot.empty()) {
        // Nothing to re-pack; leave the device untouched.
        error.clear();
        return true;
    }

    const auto was_direct_boot=isDirectBoot();
    const auto boot_slot=boot_slot_blocks_;

    // Format a blank filesystem over the same device. Direct-boot keeps its
    // boot-slot reservation exactly; the ROM is rewritten first afterwards.
    if(was_direct_boot) {
        if(!formatDirectBootEmpty(flash_,error,boot_slot))return false;
    } else if(!format(flash_,error)) {
        return false;
    }
    if(!open(flash_,*this,error))return false;

    // Lexicographic order puts every directory before its children (a parent
    // path is a prefix of its children), so parentExists always succeeds.
    std::sort(directories.begin(),directories.end());
    for(const auto& name:directories)
        if(!createDirectory(name,error))return false;

    std::vector<FileWriteView> views;
    views.reserve(snapshot.size());
    const Entry* boot_rom=nullptr;
    const SnapshotFile* boot_rom_bytes=nullptr;
    for(const auto& file:snapshot) {
        if(was_direct_boot&&isDirectBootRom(file.entry)) {
            // putFileViews cannot create the initial direct-boot ROM; it is
            // written first through putFile, which re-reserves the slot.
            boot_rom=&file.entry;boot_rom_bytes=&file;
            continue;
        }
        views.push_back({&file.entry.name,&file.bytes,file.entry.modified_time});
    }
    if(boot_rom) {
        if(!putFile(boot_rom->name,boot_rom_bytes->bytes,
                    boot_rom->modified_time,error))
            return false;
    }

    // One batch, descending size (stable, name tie-break): the write-path
    // allocator consumes records in batch order, so the batch order is the
    // FFD plan. This is free-space independent — the point of the rebuild.
    std::stable_sort(views.begin(),views.end(),
        [](const FileWriteView& left,const FileWriteView& right) {
            if(left.bytes->size()!=right.bytes->size())
                return left.bytes->size()>right.bytes->size();
            return *left.path<*right.path;
        });
    if(!putFileViews(views,error,{})) {
        // The device is blank or partially written at this point; there is no
        // rollback. Surface the error so the user can retry compact --rebuild.
        error="could not rebuild filesystem; the device may be blank, "
              "retry compact --rebuild: "+error;
        return false;
    }

    std::set<std::size_t> occupied_after;
    for(const auto& entry:entries_) {
        if(entry.directory)continue;
        for(std::size_t block=0;block<entry.block_count;++block)
            occupied_after.insert(static_cast<std::size_t>(entry.first_block)+block);
    }
    improved=occupied_after.size()<occupied_before.size();
    report.files_relocated+=snapshot.size();
    report.blocks_relocated+=occupied_before.size();
    error.clear();
    return true;
}

bool Filesystem::compactFiles(CompactionReport& report,std::string& error) {
    if(!compactPackedBlocks(report,error))return false;
    for(;;) {
        std::vector<std::size_t> candidates;
        for(std::size_t i=0;i<entries_.size();++i)
            if(!entries_[i].directory&&entries_[i].block_count&&
               entries_[i].storage==StorageType::dedicated&&
               !isDirectBootRom(entries_[i]))candidates.push_back(i);
        std::sort(candidates.begin(),candidates.end(),[this](std::size_t left,std::size_t right){
            return entries_[left].first_block>entries_[right].first_block;
        });
        bool relocated=false;
        for(const auto index:candidates) {
            const Entry original=entries_[index];std::size_t destination=0;
            if(!findBlankExtentBefore(original.first_block,original.block_count,destination,error)) {
                if(!error.empty())return false;
                continue;
            }
            std::vector<std::uint8_t> bytes;
            if(!readFile(original.name,bytes,error))return false;
            if(!programExtent(destination,bytes,error))return false;
            entries_[index].first_block=static_cast<std::uint32_t>(destination);
            if(!commit(error)) {
                entries_[index]=original;
                for(std::size_t i=0;i<original.block_count;++i)unavailable_blocks_[destination+i]=true;
                error="could not commit compacted live extent: "+error;return false;
            }
            // The second identical manifest generation makes both valid
            // superblocks reference the destination before the source is erased.
            if(!commit(error)){error="could not synchronize compacted live metadata: "+error;return false;}
            std::vector<std::size_t> source_blocks;
            source_blocks.reserve(original.block_count);

            for(std::size_t i=0;i<original.block_count;++i)
                source_blocks.push_back(
                    static_cast<std::size_t>(original.first_block)+i);

            // Overwrite-capable devices reuse the vacated source extent
            // directly once the manifest no longer references it; only NOR
            // needs the erase pass.
            if(flash_.requiresErasedBlocks()) {
                if(!flash_.prepareForErase(error)) {
                    error=
                        "could not prepare relocated source extent for erase: "+
                        error;
                    return false;
                }

                for(const auto block:source_blocks)
                    unavailable_blocks_[block]=true;

                if(!flash_.eraseBlocks(source_blocks,error)) {
                    error=
                        "could not erase relocated source extent: "+error;
                    return false;
                }

                for(const auto block:source_blocks)
                    unavailable_blocks_[block]=false;
            }
            ++report.files_relocated;report.blocks_relocated+=original.block_count;
            next_free_block_=allocationStartBlock();relocated=true;break;
        }
        if(!relocated)break;
    }
    error.clear();return true;
}

bool Filesystem::removeFile(const std::string& path,std::string& error) {
    const auto old=entries_;const auto it=std::find_if(entries_.begin(),entries_.end(),[&](const Entry& e){return e.name==path&&!e.directory;});
    if(it==entries_.end()){error="live file does not exist";return false;}
    if(isDirectBootRom(*it)){
        const auto old=entries_;entries_.erase(it);
        if(!commit(error)){entries_=old;rebuildOccupancy();return false;}
        // Direct-boot hardware ignores the manifest and executes cartridge
        // offset zero. Erasing only its first logical block invalidates the
        // ROM immediately; the remaining occupied blocks are erased lazily
        // if they are needed by the replacement.
        if(!flash_.prepareForErase(error)||!flash_.eraseBlock(0,error)) {
            error="boot ROM metadata was cleared but block 0 could not be erased: "+
                  error;return false;
        }
        next_free_block_=allocationStartBlock();error.clear();return true;
    }
    entries_.erase(it);if(commit(error))return true;entries_=old;rebuildOccupancy();return false;
}
bool Filesystem::removeDirectory(const std::string& path,std::string& error) {
    const auto old=entries_;const auto it=std::find_if(entries_.begin(),entries_.end(),[&](const Entry& e){return e.name==path&&e.directory;});
    if(it==entries_.end()){error="live directory does not exist";return false;}const auto prefix=path+'/';
    if(std::any_of(entries_.begin(),entries_.end(),[&](const Entry& e){return e.name.rfind(prefix,0)==0;})){error="live directory is not empty";return false;}
    entries_.erase(it);if(commit(error))return true;entries_=old;rebuildOccupancy();return false;
}
bool Filesystem::rename(const std::string& from,const std::string& to,std::string& error) {
    auto* source=find(from);if(!source||find(to)||!validPath(to)||!parentExists(to)){error="invalid live rename";return false;}
    if(isDirectBootRom(*source)){error="the direct-boot ROM at cartridge offset 0 is immutable";return false;}
    const auto old=entries_;
    if(source->directory){const auto prefix=from+'/';for(auto& entry:entries_)if(entry.name==from||entry.name.rfind(prefix,0)==0)entry.name=to+entry.name.substr(from.size());}
    else source->name=to;
    if(commit(error))return true;entries_=old;rebuildOccupancy();return false;
}

bool Filesystem::readFile(const std::string& path,std::vector<std::uint8_t>& bytes,
                          std::string& error) const {
    const auto* entry=find(path);if(!entry||entry->directory){error="live file does not exist";return false;}
    if(!readEntryRange(*entry,0,static_cast<std::size_t>(entry->size),bytes,error))return false;
    if(Crc32::calculate(bytes.data(),bytes.size())!=entry->crc32){error="live file checksum mismatch";return false;}
    error.clear();return true;
}

bool Filesystem::readFileRange(const std::string& path,std::size_t offset,
                               std::size_t size,std::vector<std::uint8_t>& bytes,
                               std::string& error) const {
    const auto* entry=find(path);
    if(!entry||entry->directory){error="live file does not exist";return false;}
    return readEntryRange(*entry,offset,size,bytes,error);
}

bool Filesystem::readPackedBlock(
    std::uint32_t block_index,std::uint64_t expected_generation,
    std::vector<PackedRecord>& records,
    std::vector<PackedRecordLocation>& locations,
    std::string& error) const {

    std::vector<std::uint8_t> block(NorFlash::block_size);
    if(!flash_.read(
            static_cast<std::size_t>(block_index)*NorFlash::block_size,
            block.data(),block.size(),error)) {
        error="could not read packed block "+
              std::to_string(block_index)+": "+error;
        return false;
    }

    std::uint64_t generation=0;
    if(!PackedBlock::decode(
            block,generation,records,locations,error)) {
        error="could not decode packed block "+
              std::to_string(block_index)+": "+error;
        return false;
    }
    if(generation!=expected_generation) {
        error="packed block generation does not match its manifest reference";
        return false;
    }
    error.clear();
    return true;
}

bool Filesystem::readPackedEntry(
    const Entry& entry,std::vector<std::uint8_t>& bytes,
    std::string& error) const {

    if(entry.storage!=StorageType::packed) {
        error="live entry is not stored in a packed block";
        return false;
    }

    std::vector<PackedRecord> records;
    std::vector<PackedRecordLocation> locations;
    return readPackedBlock(
               entry.first_block,entry.packed_generation,
               records,locations,error)&&
           resolvePackedRecord(entry,records,locations,bytes,error);
}

bool Filesystem::readEntryRange(const Entry& entry,std::size_t offset,
                                std::size_t size,std::vector<std::uint8_t>& bytes,
                                std::string& error,
                                const std::function<void()>& block_read) const {
    const auto file_size=static_cast<std::size_t>(entry.size);
    if(offset>file_size){error="live file read offset is out of bounds";return false;}
    const auto count=std::min(size,file_size-offset);bytes.clear();bytes.reserve(count);
    if(count==0){error.clear();return true;}
    if(entry.storage==StorageType::packed) {
        std::vector<std::uint8_t> record;
        if(!readPackedEntry(entry,record,error))return false;
        bytes.insert(
            bytes.end(),
            record.begin()+static_cast<std::ptrdiff_t>(offset),
            record.begin()+static_cast<std::ptrdiff_t>(offset+count));
        if(block_read)block_read();
        error.clear();
        return true;
    }
    const auto first=offset/NorFlash::block_size;
    const auto last=(offset+count-1)/NorFlash::block_size;
    std::vector<std::uint8_t> block(NorFlash::block_size);
    for(std::size_t index=first;index<=last;++index) {
        if(!flash_.read((entry.first_block+index)*NorFlash::block_size,
                        block.data(),block.size(),error))return false;
        const auto begin=index==first?offset%NorFlash::block_size:0;
        const auto end=index==last?((offset+count-1)%NorFlash::block_size)+1:
                                  NorFlash::block_size;
        bytes.insert(bytes.end(),block.begin()+static_cast<std::ptrdiff_t>(begin),
                     block.begin()+static_cast<std::ptrdiff_t>(end));
        if(block_read)block_read();
    }
    error.clear();return true;
}

bool Filesystem::verify(std::string& error,ScanProgress progress) const {
    std::size_t total=0;
    std::set<std::uint32_t> packed_blocks;
    for(const auto& entry:entries_)
        if(!entry.directory) {
            if(entry.storage==StorageType::packed)
                packed_blocks.insert(entry.first_block);
            else
                total+=dataBlockCount(entry.size);
        }
    total+=packed_blocks.size();
    std::size_t completed=0;
    if(progress)progress(completed,total);
    std::set<std::uint32_t> verified_packed_blocks;
    for(const auto& entry:entries_) {
        if(entry.directory) continue;
        if(entry.storage==StorageType::packed) {
            if(!verified_packed_blocks.insert(entry.first_block).second)
                continue;
            std::vector<PackedRecord> records;
            std::vector<PackedRecordLocation> locations;
            if(!readPackedBlock(
                    entry.first_block,entry.packed_generation,
                    records,locations,error))
                return false;
            for(const auto& packed_entry:entries_) {
                if(packed_entry.storage!=StorageType::packed||
                   packed_entry.first_block!=entry.first_block)
                    continue;
                if(packed_entry.packed_generation!=entry.packed_generation) {
                    error=
                        "manifest contains inconsistent packed-block generations";
                    return false;
                }
                std::vector<std::uint8_t> bytes;
                if(!resolvePackedRecord(
                        packed_entry,records,locations,bytes,error))
                    return false;
            }
            if(progress)progress(++completed,total);
            continue;
        }
        std::vector<std::uint8_t> bytes;
        if(!readEntryRange(entry,0,static_cast<std::size_t>(entry.size),bytes,error,
            [&]{if(progress)progress(++completed,total);}))return false;
        if(Crc32::calculate(bytes.data(),bytes.size())!=entry.crc32) {
            error="live file checksum mismatch";return false;
        }
    }
    error.clear();return true;
}

} // namespace ezfa3fs::live
