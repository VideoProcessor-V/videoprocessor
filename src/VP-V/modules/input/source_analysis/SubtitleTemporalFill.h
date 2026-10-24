#pragma once
#include <AnalysisLumaSource.h>
#include <VP-V/modules/input/source_analysis/SubtitleBoxDetector.h>
#include <array>
#include <algorithm>
#include <cstdlib>
namespace SubtitleTemporalFill {
using Signature=std::array<AnalysisLumaSample,32*18>;
// The donor match's search window around the cleanup box and the guard band left out next to it,
// as fractions of the picture (module findings 2026-10-24 item 7; ADR-0018 general, not fixed):
// 10% of the width and 1/9 of the height either side, a 1/270-of-the-height guard. They equal the
// former fixed 192 / 120 / 4 px exactly at 1920x1080 and scale with the source elsewhere, so a
// UHD source searches the same share of its picture as an HD one.
inline int SearchMarginX(int width) { return (192*width+960)/1920; }
inline int SearchMarginY(int height) { return (120*height+540)/1080; }
inline int GuardBand(int height) { return (std::max)(1,(4*height+540)/1080); }
inline bool Capture(const AnalysisLumaSource& source,Signature& out) {
 if(!source.IsValid())return false;
 for(int y=0;y<18;++y)for(int x=0;x<32;++x)
  if(!source.Sample((2*x+1)*source.width/64,(2*y+1)*source.height/36,out[y*32+x]))return false;
 return true;
}
inline bool Matches(const AnalysisLumaSource& source,const Signature& donor,
 const SubtitleBoxRect& cleanup,int pictureTop,int pictureBottom) {
 if(!source.IsValid() || !cleanup.Valid())return false;
 const int marginX=SearchMarginX(source.width),marginY=SearchMarginY(source.height);
 const int guard=GuardBand(source.height);
 const int left=(std::max)(0,cleanup.left-marginX);
 const int right=(std::min)(source.width,cleanup.right+marginX);
 const int top=(std::max)(pictureTop,cleanup.top-marginY);
 const int bottom=(std::min)(pictureBottom,cleanup.bottom+marginY);
 unsigned count=0;unsigned long long difference=0;
 for(int y=0;y<18;++y)for(int x=0;x<32;++x) {
  const int px=(2*x+1)*source.width/64;
  const int py=(2*y+1)*source.height/36;
  if(px<left || px>=right || py<top || py>=bottom ||
   (px>=cleanup.left-guard && px<cleanup.right+guard &&
    py>=cleanup.top-guard && py<cleanup.bottom+guard))continue;
  AnalysisLumaSample now;
  if(!source.Sample(px,py,now))return false;
  const auto& then=donor[y*32+x];
  const unsigned delta=std::abs(int(now.luma)-int(then.luma))+
   (std::abs(int(now.chromaU)-int(then.chromaU))+
    std::abs(int(now.chromaV)-int(then.chromaV)))/2;
  if(delta>120)return false;
  difference+=delta;++count;
 }
 return count>=8 && difference<=static_cast<unsigned long long>(count)*32;
}
}
