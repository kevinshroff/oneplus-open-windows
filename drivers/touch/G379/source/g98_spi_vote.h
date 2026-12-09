/* SPDX-License-Identifier: MIT */
#ifndef G98_SPI_VOTE_H
#define G98_SPI_VOTE_H
#include <stdint.h>
#define G98_SPI_VOTE_SE4 0x04000000u
#define G98_SPI_VOTE_WRAP1 0x00300000u
#define G98_SPI_VOTE_MASK (G98_SPI_VOTE_SE4|G98_SPI_VOTE_WRAP1)
#define G98_SPI_VOTE_WRAP1_PEERS 0x3bc80000u
#define G98_SPI_VOTE_REQUIRED 0x40002380u
static inline int G98SpiVoteBaseline(uint32_t before)
{
 return !(before&G98_SPI_VOTE_SE4)&&(before&G98_SPI_VOTE_REQUIRED)==G98_SPI_VOTE_REQUIRED;
}
/* Cooperative shared-GCC transition: exactly one bit in G98_SPI_VOTE_MASK
 * toggles, preserving all live foreign votes (e.g. OpenAudio/OpenChargerKeeper
 * WRAP1/SE6 votes on bits 19, 20, 21, 28). */
static inline int G98SpiVoteTransition(uint32_t current,uint32_t value)
{
 uint32_t diff=current^value;
 if((current&G98_SPI_VOTE_REQUIRED)!=G98_SPI_VOTE_REQUIRED)return 0;
 if((value&G98_SPI_VOTE_REQUIRED)!=G98_SPI_VOTE_REQUIRED)return 0;
 if(!diff||(diff&~G98_SPI_VOTE_MASK))return 0;
 return (diff&(diff-1u))==0;
}
#endif
