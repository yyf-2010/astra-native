#pragma once
#include "play_consumer.hpp"
#include "configuration_data.hpp"
#include <cmath>
#include <cstring>
namespace mc {
struct LocalPlayCursor {
    const uint8_t* data;size_t size,pos=0;
    bool skip(size_t n){if(n>size-pos)return false;pos+=n;return true;}
    bool byte(uint8_t& v){if(pos==size)return false;v=data[pos++];return true;}
    bool integer(int32_t& v){VarInt d;while(pos<size){auto r=d.push(data[pos++]);if(r==Result::invalid)return false;if(r==Result::ready){v=d.value();return true;}}return false;}
    bool count(size_t& n,size_t cap){int32_t v=0;if(!integer(v)||v<0||size_t(v)>cap)return false;n=size_t(v);return true;}
    bool boolean(){uint8_t v=0;return byte(v)&&v<=1;}
    bool option(bool& present){uint8_t v=0;if(!byte(v)||v>1)return false;present=v!=0;return true;}
    bool string(){size_t n=0;return count(n,1024)&&skip(n);}
    bool f32(){if(size-pos<4)return false;uint32_t v=(uint32_t(data[pos])<<24)|(uint32_t(data[pos+1])<<16)|(uint32_t(data[pos+2])<<8)|data[pos+3];float f;std::memcpy(&f,&v,4);return std::isfinite(f)&&skip(4);}
    bool f64(){if(size-pos<8)return false;uint64_t v=0;for(int i=0;i<8;++i)v=(v<<8)|data[pos+i];double f;std::memcpy(&f,&v,8);return std::isfinite(f)&&skip(8);}
    bool nbt(bool optional=false){uint8_t t=0;if(!byte(t))return false;if(t==0)return optional;ConfigurationSummary summary;config_detail::Scanner s{data,size,pos,summary};s.limits={32768,2048,20};if(!s.payload(t,0))return false;pos=s.offset;return true;}
    bool slot(){size_t amount=0,id=0,added=0,removed=0;if(!count(amount,127))return false;if(!amount)return true;return count(id,1504)&&count(added,0)&&count(removed,0);}
    bool idset(){size_t n=0;if(!count(n,1506))return false;if(!n)return string();for(size_t i=1;i<n;++i){size_t id=0;if(!count(id,1504))return false;}return true;}
    bool display(unsigned depth=0){
        if(depth>8)return false;
        int32_t type=0;if(!integer(type))return false;size_t n=0;
        switch(type){case 0:case 1:return true;case 2:return count(n,1504);case 3:return slot();case 4:return string();case 6:return display(depth+1)&&display(depth+1);case 7:if(!count(n,256))return false;for(size_t i=0;i<n;++i)if(!display(depth+1))return false;return true;default:return false;}
    }
    bool recipe_display(){
        int32_t type=0;if(!integer(type))return false;size_t n=0,width=0,height=0;
        if(type==0||type==1){if(type==1&&(!count(width,9)||!count(height,9)))return false;if(!count(n,81))return false;for(size_t i=0;i<n;++i)if(!display())return false;return display()&&display();}
        if(type==2){size_t time=0;return display()&&display()&&display()&&count(time,100000)&&f32();}
        if(type==3)return display()&&display()&&display();
        if(type==4)return display()&&display()&&display()&&display()&&display();
        return false;
    }
    bool done()const{return pos==size;}
};
// Explicit finite known packet subset for a passive local vanilla spectator.
// All accepted payloads are structurally consumed; caller trace retains full raw data.
// Unknown IDs/variants fail, no blanket skip, no command requests/enumeration.
class LocalPlay final:public PlayConsumer {
    bool batch_=false,teleported_=false,loaded_=false,have_batch_=false;
    size_t batch_chunks_=0;
    bool finish_loading(PlayReply reply){if(teleported_&&have_batch_&&!loaded_){const uint8_t packet[]={0x2b};if(!reply.send(reply.context,packet,1))return false;loaded_=true;}return true;}
public:
    size_t packets=0,chunks=0,teleport_replies=0,batch_replies=0;
    bool allows_large(int32_t id,size_t n)const override{return id==0x2c&&n<=32768;}
    bool loaded() const{return loaded_;}
    PlayHandling accept(const uint8_t* p,size_t n,PlayReply reply) override {
        LocalPlayCursor r{p,n};int32_t id=0,v=0;size_t a=0,b=0,c=0;uint8_t flag=0;bool present=false;bool valid=false;
        if(n>32768||!r.integer(id))return PlayHandling::malformed;
        switch(id){
        case 0x00:valid=true;break; // bundle delimiter, exact empty body
        case 0x0a:valid=r.count(a,3)&&r.boolean();break;
        case 0x3e:valid=r.byte(flag)&&!(flag&0xf0)&&r.f32()&&r.f32();break;
        case 0x67:valid=r.count(a,8);break;
        case 0x22:valid=r.skip(4)&&r.skip(1);break;
        case 0x26:valid=r.byte(flag)&&flag<=13&&r.f32();break;
        case 0x6f:valid=r.skip(16)&&r.boolean();break;
        case 0x65:valid=r.f32()&&r.count(a,INT32_MAX)&&r.count(a,INT32_MAX);break;
        case 0x66:valid=r.f32()&&r.count(a,100)&&r.f32();break;
        case 0x7d:valid=r.f32()&&r.boolean();break;
        case 0x7e:valid=r.count(a,1000000);break;
        case 0x5c:valid=r.integer(v)&&r.integer(v);break;
        case 0x5d:case 0x6d:valid=r.count(a,128);break;
        case 0x2a:valid=r.f64()&&r.f64()&&r.f64()&&r.f64()&&r.count(a,INT32_MAX)&&r.count(a,INT32_MAX)&&r.count(a,INT32_MAX)&&r.count(a,INT32_MAX);break;
        case 0x5f:valid=r.string()&&r.skip(8)&&r.f32()&&r.f32();break;
        case 0x4a:valid=true;for(int i=0;i<8&&valid;++i)valid=r.boolean();break;
        case 0x54:valid=r.nbt()&&r.option(present);if(valid&&present)valid=r.count(a,16384)&&r.skip(a);break;
        case 0x12:valid=r.count(a,128)&&r.count(a,INT32_MAX)&&r.count(b,128);for(size_t i=0;i<b&&valid;++i)valid=r.slot();valid=valid&&r.slot();break;
        case 0x14:valid=r.count(a,128)&&r.count(a,INT32_MAX)&&r.skip(2)&&r.slot();break;
        case 0x83:
            valid=r.count(a,128);for(size_t i=0;i<a&&valid;++i){valid=r.string()&&r.count(b,1505);for(size_t j=0;j<b&&valid;++j)valid=r.count(c,1504);}
            valid=valid&&r.count(a,2048);for(size_t i=0;i<a&&valid;++i)valid=r.idset()&&r.display();break;
        case 0x48:
            valid=r.count(a,1024);for(size_t i=0;i<a&&valid;++i){valid=r.count(b,INT32_MAX)&&r.recipe_display()&&r.integer(v)&&r.count(b,12)&&r.option(present);if(valid&&present){valid=r.count(b,81);for(size_t j=0;j<b&&valid;++j)valid=r.idset();}valid=valid&&r.byte(flag)&&!(flag&~3u);}valid=valid&&r.boolean();break;
        case 0x10:{
            // Unsolicited declaration only: no command query, enumeration request or execution.
            size_t nodes=0;valid=r.count(nodes,1024)&&nodes!=0;
            for(size_t i=0;i<nodes&&valid;++i){
                uint8_t node_flags=0;valid=r.byte(node_flags)&&!(node_flags&0xc0)&&((node_flags&3)!=3)&&r.count(a,nodes);
                for(size_t j=0;j<a&&valid;++j)valid=r.count(b,nodes-1);
                if(valid&&(node_flags&8))valid=r.count(b,nodes-1);
                if(valid&&(node_flags&3))valid=r.string();
                if(valid&&(node_flags&3)==2){
                    valid=r.count(a,56);if(!valid)break;
                    switch(a){
                    case 1:case 2:case 3:case 4:{uint8_t f=0;valid=r.byte(f)&&!(f&~3u);size_t width=(a==1||a==3)?4:8;if(valid&&(f&1))valid=r.skip(width);if(valid&&(f&2))valid=r.skip(width);break;}
                    case 5:valid=r.count(b,2);break;
                    case 6:case 31:valid=r.byte(flag)&&!(flag&~3u);break;
                    case 43:valid=r.skip(4);break;
                    case 44:case 45:case 46:case 47:case 48:valid=r.string();break;
                    case 0:case 7:case 8:case 9:case 10:case 11:case 12:case 13:case 14:case 15:case 16:case 17:case 18:case 20:case 21:case 23:case 24:case 25:case 26:case 27:case 28:case 29:case 30:case 32:case 33:case 34:case 36:case 37:case 38:case 39:case 40:case 41:case 42:case 49:case 50:case 51:case 55:case 56:break;
                    default:valid=false;break;
                    }
                }
                if(valid&&(node_flags&16))valid=r.string();
            }
            valid=valid&&r.count(a,nodes?nodes-1:0);break;
        }
        case 0x44:
            valid=r.byte(flag)&&r.count(a,128);for(size_t i=0;i<a&&valid;++i){valid=r.skip(16);if(valid&&(flag&1)){valid=r.string()&&r.count(b,16);for(size_t j=0;j<b&&valid;++j){valid=r.string()&&r.string()&&r.option(present);if(valid&&present)valid=r.string();}}if(valid&&(flag&2)){valid=r.option(present);if(valid&&present)valid=r.skip(24)&&r.count(b,4096)&&r.skip(b)&&r.count(b,4096)&&r.skip(b);}if(valid&&(flag&4))valid=r.count(b,3);if(valid&&(flag&8))valid=r.count(b,1);if(valid&&(flag&16))valid=r.count(b,INT32_MAX);if(valid&&(flag&32)){valid=r.option(present);if(valid&&present)valid=r.nbt();}if(valid&&(flag&128))valid=r.integer(v);if(valid&&(flag&64))valid=r.boolean();}break;
        case 0x61:
            valid=r.count(a,INT32_MAX);present=false;for(size_t i=0;i<128&&valid;++i){if(!r.byte(flag)){valid=false;break;}if(flag==255){present=true;break;}valid=r.count(b,32);if(!valid)break;switch(b){case 0:valid=r.skip(1);break;case 1:valid=r.integer(v);break;case 3:valid=r.f32();break;case 4:valid=r.string();break;case 8:valid=r.boolean();break;default:valid=false;break;}}valid=valid&&present;break;
        case 0x81:
            valid=r.count(a,INT32_MAX)&&r.count(a,128);for(size_t i=0;i<a&&valid;++i){valid=r.count(b,34)&&r.f64()&&r.count(b,32);for(size_t j=0;j<b&&valid;++j)valid=r.string()&&r.f64()&&r.byte(flag)&&flag<=2;}break;
        case 0x80:
            valid=r.boolean()&&r.count(a,1024);for(size_t i=0;i<a&&valid;++i){valid=r.string()&&r.option(present);if(valid&&present)valid=r.string();valid=valid&&r.option(present);if(valid&&present){valid=r.nbt()&&r.nbt()&&r.slot()&&r.count(b,2);if(valid){if(r.size-r.pos<4){valid=false;break;}uint32_t flags=(uint32_t(r.data[r.pos])<<24)|(uint32_t(r.data[r.pos+1])<<16)|(uint32_t(r.data[r.pos+2])<<8)|r.data[r.pos+3];valid=r.skip(4)&&!(flags&~7u);if(valid&&(flags&1))valid=r.string();}valid=valid&&r.f32()&&r.f32();}valid=valid&&r.count(b,128);for(size_t j=0;j<b&&valid;++j){valid=r.count(c,128);for(size_t k=0;k<c&&valid;++k)valid=r.string();}valid=valid&&r.boolean();}valid=valid&&r.count(a,1024);for(size_t i=0;i<a&&valid;++i)valid=r.string();valid=valid&&r.count(a,1024);for(size_t i=0;i<a&&valid;++i){valid=r.string()&&r.count(b,128);for(size_t j=0;j<b&&valid;++j){valid=r.string()&&r.option(present);if(valid&&present)valid=r.skip(8);}}valid=valid&&r.boolean();break;
        case 0x46:{
            int32_t teleport=0;valid=r.integer(teleport)&&teleport>=0;for(int i=0;i<6&&valid;++i)valid=r.f64();valid=valid&&r.f32()&&r.f32();if(valid){if(r.size-r.pos!=4)valid=false;else{uint32_t flags=(uint32_t(r.data[r.pos])<<24)|(uint32_t(r.data[r.pos+1])<<16)|(uint32_t(r.data[r.pos+2])<<8)|r.data[r.pos+3];valid=!(flags&~511u)&&r.skip(4);}}if(!valid||!r.done())return PlayHandling::malformed;
            uint8_t out[6]={0};size_t length=1+encode(teleport,out+1);if(!reply.send(reply.context,out,length))return PlayHandling::malformed;teleported_=true;++teleport_replies;if(!finish_loading(reply))return PlayHandling::malformed;break;
        }
        case 0x0c:if(batch_||!r.done())return PlayHandling::malformed;batch_=true;batch_chunks_=0;valid=true;break;
        case 0x2c:
            valid=batch_&&r.skip(8)&&r.count(a,6);for(size_t i=0;i<a&&valid;++i){valid=r.count(b,5)&&r.count(b,256)&&r.skip(b*8);}valid=valid&&r.count(a,16384)&&r.skip(a)&&r.count(a,128);for(size_t i=0;i<a&&valid;++i)valid=r.skip(3)&&r.count(b,256)&&r.nbt(true);
            for(int i=0;i<4&&valid;++i)valid=r.count(a,64)&&r.skip(a*8);
            for(int i=0;i<2&&valid;++i){valid=r.count(a,128);for(size_t j=0;j<a&&valid;++j)valid=r.count(b,2048)&&b==2048&&r.skip(b);}
            if(valid&&r.done()){++batch_chunks_;++chunks;}break;
        case 0x0b:{valid=batch_&&r.count(a,128)&&a==batch_chunks_;if(!valid||!r.done())return PlayHandling::malformed;const uint8_t out[]={0x0a,0x40,0,0,0};if(!reply.send(reply.context,out,5))return PlayHandling::malformed;batch_=false;have_batch_=true;++batch_replies;if(!finish_loading(reply))return PlayHandling::malformed;break;}
        default:return PlayHandling::unsupported;
        }
        if(!valid||!r.done())return PlayHandling::malformed;
        ++packets;return PlayHandling::accepted;
    }
};
}
