/* SPDX-License-Identifier: MIT */
#include "g98_poll.h"
static int Stopped(const G98_POLL_IO*io,G98_POLL_RESULT*r)
{
 if(!io->StopRequested(io->Context))return 0;r->Code=G98_POLL_CANCELLED;return 1;
}
static int Clock(const G98_POLL_IO*io,G98_POLL_RESULT*r,uint64_t begin,uint64_t*previous)
{
 uint64_t now=io->NowUs(io->Context);
 if(now<begin||now<*previous||(r->Limit!=G98_EPOCH_CYCLES&&now-begin>(r->Limit>3000u?G98_PLAY_DEADLINE_US:G98_POLL_DEADLINE_US))){r->Code=G98_POLL_CLOCK;return 0;}
 *previous=now;r->ElapsedUs=(uint32_t)(now-begin);return 1;
}
static int Irq(const G98_POLL_IO*io,G98_POLL_RESULT*r,G98_POLL_RECORD*f,uint32_t index)
{
 G98_POLL_IRQ*s=&f->Irq[index];r->IrqReadAttempts++;
 if(!io->SampleIrq(io->Context,s)||s->Control!=0xc0||s->Config!=0xe2||s->Input>1||s->Status>1){r->Code=G98_POLL_IRQ_ERROR;return 0;}
 f->IrqMask|=1u<<index;return 1;
}
static int ReadPrefix(const G98_POLL_IO*io,G98_POLL_RESULT*r,G98_POLL_RECORD*f,uint32_t retry,uint64_t begin,uint64_t*previous)
{
 if(Stopped(io,r))return 0;
 if(!Irq(io,r,f,retry?2:0)||!Clock(io,r,begin,previous))return 0;
 r->ReadAttempts++;if(!io->Read(io->Context,retry?G98_READ_RETRY:G98_READ_PREFETCH,G98_TOUCH_ADDRESS,f->Bytes,G98_PREFETCH)){r->Code=G98_POLL_READ;return 0;}
 f->ReadBytes=G98_PREFETCH;r->BusQuiescent=io->Quiet(io->Context)!=0;
 if(!r->BusQuiescent){r->Code=G98_POLL_QUIET;return 0;}
 if(!Irq(io,r,f,retry?3:1)||!Clock(io,r,begin,previous))return 0;
 G98DecodeReport(f->Bytes,f->ReadBytes,&f->Frame);return 1;
}
int G98Poll(const G98_POLL_IO*io,G98_POLL_RESULT*r)
{
 uint64_t begin,previous;uint32_t i,j;uint8_t*p;
 if(!r)return 0;p=(uint8_t*)r;for(j=0;j<sizeof(*r);j++)p[j]=0;
 if(!io||!io->Read||!io->Clear||!io->Quiet||!io->WaitTenMs||!io->NowUs||!io->Stage||!io->Publish||!io->SampleIrq||!io->StopRequested||!io->Advance||io->Limit==0||io->Limit>G98_POLL_CYCLES){r->Code=G98_POLL_ARGUMENT;return 0;}
 r->Limit=io->Limit;begin=previous=io->NowUs(io->Context);r->BusQuiescent=io->Quiet(io->Context)!=0;
 if(!r->BusQuiescent){r->Code=G98_POLL_QUIET;return 0;}
 for(i=0;i<io->Limit;i++){
  G98_POLL_RECORD*f=&r->Records[i%G98_POLL_RECORDS];if(Stopped(io,r))break;if(i)io->WaitTenMs(io->Context);
  if(!Clock(io,r,begin,&previous))break;
  if(Stopped(io,r))break;
  for(j=0;j<sizeof(*f);j++)((uint8_t*)f)[j]=0;r->Cycles=i+1;
  if(!ReadPrefix(io,r,f,0,begin,&previous))break;
  if(Stopped(io,r))break;
  if(G98RetryablePrefix(f->Bytes,f->ReadBytes)){
   for(j=0;j<G98_PREFETCH;j++)f->First[j]=f->Bytes[j];f->FirstReadBytes=G98_PREFETCH;f->RetryKind=G98RetryablePrefix(f->Bytes,f->ReadBytes);r->ReadRetries++;
   if(!ReadPrefix(io,r,f,1,begin,&previous))break;
   if(Stopped(io,r))break;
   if(f->Frame.HeaderChecked&&f->Frame.HeaderValid&&!f->Frame.Error)r->PrefixesRecovered++;
  }
  if(f->Frame.Kind==G98_FRAME_MORE){
   uint32_t tail=f->Frame.TailBytes;if(tail<8||tail>64||f->Frame.MeaningfulBytes!=G98_PREFETCH+tail){r->Code=G98_POLL_DECODE;break;}
   r->ReadAttempts++;r->TailReads++;f->TailRead=1;
   if(!io->Read(io->Context,G98_READ_TAIL,G98_TAIL_ADDRESS,f->Bytes+G98_PREFETCH,tail)){r->Code=G98_POLL_READ;break;}
   f->ReadBytes+=tail;r->BusQuiescent=io->Quiet(io->Context)!=0;if(!r->BusQuiescent){r->Code=G98_POLL_QUIET;break;}
   if(!Clock(io,r,begin,&previous))break;
   G98DecodeReport(f->Bytes,f->ReadBytes,&f->Frame);
  }
  if(Stopped(io,r))break;
  if(f->Frame.Kind==G98_FRAME_IDLE){r->IdleRecords++;f->ElapsedUs=r->ElapsedUs;if(!io->Advance(io->Context)){r->Code=G98_POLL_ADVANCE_ERROR;break;}continue;}
  if(!G98ReportClearable(f->Bytes,f->ReadBytes)){
   /* 2026-11-27: a frame that still fails its checksum (a >2-finger frame is read in two transfers and the
    * controller can update its buffer in between), or an unsupported event (gesture/pen/unknown flags), is
    * acknowledged and dropped instead of ending the session. Ending it here killed touch until reboot: one torn
    * 3-finger frame (body checksum 0x054F vs 0x0460) was followed by restarts that never succeeded. Releases are
    * header-only frames with no body checksum, so dropping a torn move frame cannot leave a contact stuck. */
   r->ControlRecords++;   /* counted as a non-contact record: G98_POLL_RESULT has a fixed ABI size */
   f->ClearAttempted=1;r->ClearAttempts++;
   if(!io->Clear(io->Context)){r->Code=G98_POLL_CLEAR;break;}
   f->ClearCompleted=1;r->ClearCompleted++;
   r->BusQuiescent=io->Quiet(io->Context)!=0;if(!r->BusQuiescent){r->Code=G98_POLL_QUIET;break;}
   if(!Clock(io,r,begin,&previous))break;f->ElapsedUs=r->ElapsedUs;
   if(!io->Advance(io->Context)){r->Code=G98_POLL_ADVANCE_ERROR;break;}
   continue;
  }
  if(f->Frame.Kind==G98_FRAME_CONTACTS){
   if(!io->Stage(io->Context,f->Bytes,f->ReadBytes,previous)){r->Code=G98_POLL_STAGE;break;}
   if(!Clock(io,r,begin,&previous))break;
  }
  f->ClearAttempted=1;r->ClearAttempts++;
  if(!io->Clear(io->Context)){r->Code=G98_POLL_CLEAR;break;}
  f->ClearCompleted=1;r->ClearCompleted++;
  r->BusQuiescent=io->Quiet(io->Context)!=0;if(!r->BusQuiescent){r->Code=G98_POLL_QUIET;break;}
  if(!Clock(io,r,begin,&previous))break;f->ElapsedUs=r->ElapsedUs;
  if(f->Frame.Kind==G98_FRAME_CONTACTS){
   r->ContactRecords++;
   if(!io->Publish(io->Context,f->Bytes,f->ReadBytes)){r->Code=G98_POLL_PUBLISH;break;}
   if(!Clock(io,r,begin,&previous))break;
  }else r->ControlRecords++;
  if(!io->Advance(io->Context)){r->Code=G98_POLL_ADVANCE_ERROR;break;}
 }
 if(r->Code!=G98_POLL_QUIET){r->BusQuiescent=io->Quiet(io->Context)!=0;if(!r->BusQuiescent)r->Code=G98_POLL_QUIET;}
 if(r->Code==0&&r->BusQuiescent)Clock(io,r,begin,&previous);
 return r->Code==0&&r->Cycles==io->Limit&&r->BusQuiescent;
}
