#pragma once
#include "score-check.h"
#include <cmath>
#include <regex>
// Compact ABC for automatic lyric arrangements. One voiced bar per lyric
// phrase allocation, in input order, then a resolved instrumental cadence.
static std::string lyric_arrangement(const std::string &lyrics,const std::string &style,unsigned seed,float seconds,float *planned_seconds) {
 struct Section {std::string name; int lines=0;}; std::vector<Section> parts;std::string label="verse";bool start=true;int lines=0;
 for(const auto &raw:score_lines(lyrics)){std::string s;if(score_label_line(raw,&s)){label=score_lower(s);start=true;continue;}if(score_trim(raw).empty())continue;if(start){parts.push_back({label,0});start=false;}int weight = seconds <= 0 ? std::max(1,(int)std::ceil(score_line_words(raw)/10.f)) : 1; parts.back().lines+=weight;lines+=weight;}
 if(!lines)return {};
 std::smatch m;int bpm=96;static const std::regex tempo("([0-9]{2,3})\\s*bpm",std::regex_constants::icase);if(std::regex_search(style,m,tempo))bpm=std::clamp(std::stoi(m[1]),45,220);
 const int bars=seconds<=0 ? std::clamp(lines+(lines>16?4:2),4,320) : std::clamp((int)std::round(seconds*bpm/240.0),6,320);const int outro=bars>16?4:2;const int body=std::max((int)parts.size(),bars-outro);int used=0, cumulative=0;
 const char* keys[]={"Dm","Em","Am"};const char* notes[]={"D","E","A"};int key=seed%3;std::string root=notes[key];std::string abc="X:1\nM:4/4\nL:1/8\nQ:1/4="+std::to_string(bpm)+"\nV: Vocal\nV: Ins\nK:"+keys[key]+"\n";
 for(size_t i=0;i<parts.size();i++){auto &part=parts[i];cumulative+=part.lines;int end=std::clamp((int)std::round((double)cumulative*body/lines),used+1,body-(int)(parts.size()-i-1));bool hook=score_label_is_chorus(part.name);abc+="% "+(hook?std::string("chorus"):part.name)+"\nV: Vocal\n";for(int j=used;j<end;j++){abc+=hook?(j%2?root+"6z2|":root+"4G4|"):(j%2?root+"2z2"+root+"2z2|":root+"2F2"+root+"4|");}abc+="\n";used=end;}
 abc+="% outro\nV: Vocal\nZ"+std::to_string(outro)+"|\nV: Ins\n";for(int i=0;i<outro-1;i++)abc+=(i%2?"G4F4|":"A4G4|");abc+=root+"6z2|]\n";*planned_seconds=(used+outro)*240.f/bpm;return abc;
}
