// Private scalar-lighting experiment. Separate from the shared NR codec.
Texture2D<float4> Input : register(t0);
Texture2D<float4> Source : register(t1);
Texture2D<float4> Depth : register(t2);
Texture2D<float4> Motion : register(t3);
Texture2D<float> History : register(t4);
RWTexture2D<float4> Target : register(u0);
RWTexture2D<float> Payload : register(u1);
cbuffer Params : register(b0)
{
    uint Mode, Width, Height, GridWidth;
    uint GridHeight, DepthWidth, DepthHeight, DepthBaseX;
    uint DepthBaseY, MotionWidth, MotionHeight, MotionBaseX;
    uint MotionBaseY, RenderWidth, RenderHeight, OutputHalf;
    float MvScaleX, MvScaleY, GuideOffsetX, GuideOffsetY;
    float CancelJitterX, CancelJitterY, PreExposure, HistoryWeight;
    float MaxStops, SourceFull, SourceZero, LowSignal;
    float DepthTolerance, Epsilon;
    uint ResolvedSource, SourceDistribution;
};
static const float3 Luma = float3(.2126,.7152,.0722);
float3 sceneLog(float3 rgb) { return log2(max(rgb / PreExposure,0) + Epsilon); }
float sourceTrust(float3 a, float3 b)
{
    float3 change = abs(a-b);
    return saturate((SourceZero-max(change.x,max(change.y,change.z))) / (SourceZero-SourceFull));
}
float depthAt(float2 uv)
{
    int2 p = int2(floor((uv + float2(GuideOffsetX,GuideOffsetY)) * float2(DepthWidth,DepthHeight)));
    p = clamp(p,0,int2(DepthWidth,DepthHeight)-1) + int2(DepthBaseX,DepthBaseY);
    return Depth.Load(int3(p,0)).r;
}
float2 displacement(float2 uv)
{
    int2 p = int2(floor((uv + float2(GuideOffsetX,GuideOffsetY)) * float2(MotionWidth,MotionHeight)));
    p = clamp(p,0,int2(MotionWidth,MotionHeight)-1) + int2(MotionBaseX,MotionBaseY);
    return Motion.Load(int3(p,0)).xy * float2(MvScaleX,MvScaleY)/float2(MotionWidth,MotionHeight)
           - float2(CancelJitterX,CancelJitterY);
}
bool depthMatch(float d, float lo, float hi)
{
    float tolerance = DepthTolerance * max(max(abs(lo),abs(hi)),1e-4);
    return isfinite(d) && d >= lo-tolerance && d <= hi+tolerance;
}
// Nine R32 scalars per cell in a 3x3 block, plus a separate header row. Keep
// all evidence full precision; confidence and the -1 invalid sentinel are not packed.
int2 address(int2 cell, uint index)
{
    uint columns=SourceDistribution?3:4, rows=SourceDistribution?3:2;
    return cell*int2(columns,rows)+int2(index%columns,1+index/columns);
}
float scalar(int2 cell, uint index) { return History.Load(int3(address(cell,index),0)); }
float4 field(int2 cell) { return float4(scalar(cell,0),scalar(cell,1),scalar(cell,2),scalar(cell,3)); }
float4 guide(int2 cell) { return float4(scalar(cell,4),scalar(cell,5),scalar(cell,6),scalar(cell,7)); }
float gridAxis(float pixel, uint extent, uint cells)
{
    if(cells<=1)return 0;
    float previous=(cells-2)*8+4;
    float last=(cells-1)*8+(extent-(cells-1)*8)*.5;
    return pixel>previous ? (cells-2)+(pixel-previous)/(last-previous) : pixel/8-.5;
}
float2 gridAt(float2 pixel)
{
    return float2(gridAxis(pixel.x,Width,GridWidth),gridAxis(pixel.y,Height,GridHeight));
}
void extract(uint2 cell)
{
    float edit=0,sourceLogLuma=0,count=0,lo=1e30,hi=-1e30;
    float3 src=0;
    bool valid=true;
    // The input render jitter is not the resolved color sampling phase. The adapter
    // establishes the fixed post-DLSS lattice; every populated pixel must also be stationary.
    bool stationary=ResolvedSource==1 && SourceDistribution==1;
    // Full-resolution current RGB is measured, never temporally averaged.
    for(uint y=0;y<8;++y)for(uint x=0;x<8;++x)
    {
        uint2 p=cell*8+uint2(x,y);
        if(p.x>=Width || p.y>=Height)continue;
        float3 s=Source.Load(int3(p,0)).rgb, c=Input.Load(int3(p,0)).rgb;
        float d=depthAt((p+.5)/float2(Width,Height));
        if(stationary)
        {
            float2 movedHere=displacement((p+.5)/float2(Width,Height));
            stationary=all(isfinite(movedHere))&&all(movedHere==0);
        }
        bool ok=all(isfinite(s))&&all(isfinite(c))&&all(s>=0)&&all(c>=0)&&isfinite(d);
        valid=valid&&ok;
        if(!ok)continue;
        src+=s/PreExposure;
        float logLuma=log2(dot(s/PreExposure,Luma)+Epsilon);
        sourceLogLuma+=logLuma;
        edit+=log2(dot(c/PreExposure,Luma)+Epsilon)-logLuma;
        lo=min(lo,d);hi=max(hi,d);count+=1;
    }
    float E=count>0?edit/count:0;
    float sourceLogMean=sourceLogLuma/max(count,1);
    float3 logSource=log2(src/max(count,1)+Epsilon);
    bool finiteField=isfinite(E)&&isfinite(sourceLogMean)&&all(isfinite(logSource))&&isfinite(lo)&&isfinite(hi);
    if(!finiteField){E=0;sourceLogMean=0;logSource=0;lo=0;hi=0;}
    valid=valid&&finiteField&&count>0&&dot(src/max(count,1),Luma)>LowSignal;
    valid=valid&&(hi-lo<=DepthTolerance*max(max(abs(lo),abs(hi)),1e-4));
    float H=E,confidence=0;
    float2 center=cell*8+min(uint2(8,8),uint2(Width,Height)-cell*8)*.5;
    // Sample a deterministic native texel center; the coarse-field centroid is
    // separate so zero motion still addresses precisely its own history cell.
    float2 uv=(min(cell*8+4,uint2(Width,Height)-1)+.5)/float2(Width,Height);
    float2 moved=displacement(uv),prevPixel=center+moved*float2(Width,Height);
    float2 prevUv=prevPixel/float2(Width,Height);
    if(valid && History.Load(int3(0,0,0))==1 && all(isfinite(prevUv)) && all(prevUv>=0)&&all(prevUv<1))
    {
        // In particular, zero motion MUST map to this exact coarse cell, even
        // for partial right/bottom tiles. A half-pixel bias changes static light.
        float2 g=gridAt(prevPixel);
        int2 base=int2(floor(g));float2 f=frac(g);
        float total=0,old=0;
        for(int y=0;y<2;++y)for(int x=0;x<2;++x)
        {
            int2 tap=clamp(base+int2(x,y),0,int2(GridWidth,GridHeight)-1);
            float4 history=field(tap), s=guide(tap);
            float weight=(x?f.x:1-f.x)*(y?f.y:1-f.y);
            bool ok=s.a>=0&&all(isfinite(history))&&all(isfinite(s))&&depthMatch(lo,history.z,history.w)&&depthMatch(hi,history.z,history.w);
            if(!ok || weight<=0)continue; // Never multiply rejected NaNs by zero.
            float trust=sourceTrust(logSource,s.rgb);
            if(stationary)
            {
                float previousLogMean=scalar(tap,8);
                if(!isfinite(previousLogMean))continue;
                trust=min(trust,saturate((SourceZero-abs(sourceLogMean-previousLogMean))/(SourceZero-SourceFull)));
            }
            weight*=trust;
            old+=history.x*weight;total+=weight;
        }
        if(total>1e-5)
        {
            confidence=saturate(total);
            H=E+clamp(HistoryWeight*confidence*(old/total-E),-MaxStops,MaxStops);
        }
    }
    Payload[address(cell,0)]=H;
    Payload[address(cell,1)]=E;
    Payload[address(cell,2)]=lo;
    Payload[address(cell,3)]=hi;
    // -1 invalid source, 0 valid but no admitted predecessor, >0 current correction.
    Payload[address(cell,4)]=logSource.x;
    Payload[address(cell,5)]=logSource.y;
    Payload[address(cell,6)]=logSource.z;
    Payload[address(cell,7)]=valid?confidence:-1;
    if(SourceDistribution)Payload[address(cell,8)]=sourceLogMean;
    if(all(cell==0))Payload[uint2(0,0)]=0; // CPU freeze alone enables a predecessor.
}
void apply(uint2 p)
{
    int2 nearest=min(p/8,uint2(GridWidth-1,GridHeight-1));
    float4 center=field(nearest), source=guide(nearest);
    if(source.a<=0)return; // Rejected cells cannot borrow a neighboring lighting correction.
    float d=depthAt((p+.5)/float2(Width,Height));
    if(!depthMatch(d,center.z,center.w))return;
    float2 g=gridAt(p+.5);int2 base=int2(floor(g));float2 f=frac(g);
    float delta=0,total=0,accepted=0;
    for(int y=0;y<2;++y)for(int x=0;x<2;++x)
    {
        int2 tap=clamp(base+int2(x,y),0,int2(GridWidth,GridHeight)-1);
        float4 h=field(tap),s=guide(tap);
        float weight=(x?f.x:1-f.x)*(y?f.y:1-f.y);
        if(weight<=0)continue;
        total+=weight; // Missing/invalid taps must fade gain, never inflate it by renormalization.
        if(s.a<0 || !all(isfinite(h)) || !all(isfinite(s)) || !depthMatch(d,h.z,h.w))continue;
        // A same-frame albedo/shading gradient is not a temporal source change.
        // Valid zero-correction cells contribute zero, rather than inflating
        // neighboring gain through normalization over admitted taps only.
        if(s.a>0){delta+=(h.x-h.y)*weight;accepted+=weight;}
    }
    if(total<=1e-5 || accepted<=1e-5)return;
    // Fade to zero on the admitted side of a rejection boundary. The strict
    // nearest-cell gate above prevents any correction leaking into changed light.
    float localCap=MaxStops*saturate(source.a);
    delta=clamp(delta/accepted*saturate(2*accepted/total-1),-localCap,localCap);
    if(delta==0)return;
    float4 current=Target[p];
    float3 corrected=current.rgb*exp2(delta);
    bool representable=!OutputHalf || all(abs(corrected)<=65504);
    if(all(isfinite(current))&&all(isfinite(corrected))&&representable)Target[p]=float4(corrected,current.a);
}
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if(Mode==0){if(id.x<GridWidth&&id.y<GridHeight)extract(id.xy);}
    else if(Mode==1){if(id.x<Width&&id.y<Height)apply(id.xy);}
}
