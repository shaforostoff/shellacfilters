/*
*	File:		Declick.cpp
*	
*	Version:	1.0
* 
*	Created:	8/20/26
*	
*	Copyright:  Copyright (c) 2026 ShellacFilters, MIT license as the rest of the tree
* 
*	Disclaimer:	IMPORTANT:  This Apple software is supplied to you by Apple Computer, Inc. ("Apple") in 
*				consideration of your agreement to the following terms, and your use, installation, modification 
*				or redistribution of this Apple software constitutes acceptance of these terms.  If you do 
*				not agree with these terms, please do not use, install, modify or redistribute this Apple 
*				software.
*
*				In consideration of your agreement to abide by the following terms, and subject to these terms, 
*				Apple grants you a personal, non-exclusive license, under Apple's copyrights in this 
*				original Apple software (the "Apple Software"), to use, reproduce, modify and redistribute the 
*				Apple Software, with or without modifications, in source and/or binary forms; provided that if you 
*				redistribute the Apple Software in its entirety and without modifications, you must retain this 
*				notice and the following text and disclaimers in all such redistributions of the Apple Software. 
*				Neither the name, trademarks, service marks or logos of Apple Computer, Inc. may be used to 
*				endorse or promote products derived from the Apple Software without specific prior written 
*				permission from Apple.  Except as expressly stated in this notice, no other rights or 
*				licenses, express or implied, are granted by Apple herein, including but not limited to any 
*				patent rights that may be infringed by your derivative works or by other works in which the 
*				Apple Software may be incorporated.
*
*				The Apple Software is provided by Apple on an "AS IS" basis.  APPLE MAKES NO WARRANTIES, EXPRESS OR 
*				IMPLIED, INCLUDING WITHOUT LIMITATION THE IMPLIED WARRANTIES OF NON-INFRINGEMENT, MERCHANTABILITY 
*				AND FITNESS FOR A PARTICULAR PURPOSE, REGARDING THE APPLE SOFTWARE OR ITS USE AND OPERATION ALONE 
*				OR IN COMBINATION WITH YOUR PRODUCTS.
*
*				IN NO EVENT SHALL APPLE BE LIABLE FOR ANY SPECIAL, INDIRECT, INCIDENTAL OR CONSEQUENTIAL 
*				DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS 
*				OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) ARISING IN ANY WAY OUT OF THE USE, 
*				REPRODUCTION, MODIFICATION AND/OR DISTRIBUTION OF THE APPLE SOFTWARE, HOWEVER CAUSED AND WHETHER 
*				UNDER THEORY OF CONTRACT, TORT (INCLUDING NEGLIGENCE), STRICT LIABILITY OR OTHERWISE, EVEN 
*				IF APPLE HAS BEEN ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
*/
/*=============================================================================
	Declick.cpp
	
=============================================================================*/
#include "Declick.h"

/*  There is no per-sample DSP written out here, and that is deliberate: the
 *  algorithm is a block-based autoregressive fit, detect and least-squares
 *  interpolate, and it lives in declick_core.cpp so that the foobar2000 DSP,
 *  the offline CLI, the VST and this Audio Unit are all running the identical
 *  code. What belongs in this file is only what an AU has to do that the
 *  others do not:
 *
 *    - notice slider changes, since like a VST an AU is only told about them
 *      by being asked for the value (updateConfig(), below). The sample rate
 *      it does get told about, at Initialize(), which is where the one
 *      allocation a rate change forces is taken off the render thread,
 *    - hand the host n samples out for every n in, which the core manages
 *      through the pre-roll that prime() installs,
 *    - declare the latency and the tail, and re-declare the latency when a
 *      parameter resizes the pipeline,
 *    - dither on the way down to 32 bit float.
 *
 *  The core is push/pull rather than in-place because it holds cfg.latency
 *  samples of lookahead. prime() has already fed it that many zeros, which
 *  makes available() >= n hold after any push of n, so the pull below can
 *  never come up short and the loop stays a plain one-in-one-out. Those zeros
 *  are also what GetLatency() declares: the emitted stream is aligned with the
 *  input, delayed by cfg.latency.
 */


//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

COMPONENT_ENTRY(Declick)


//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//	Declick::Declick
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
Declick::Declick(AudioUnit component)
	: AUEffectBase(component)
{
	CreateElements();
	Globals()->UseIndexedParameters(kParameterSlots);
	SetParameter(kParam_A, kDefaultValue_ParamA );
	SetParameter(kParam_F, kDefaultValue_ParamF );
	SetParameter(kParam_H, kDefaultValue_ParamH );
	SetParameter(kParam_I, kDefaultValue_ParamI );
	SetParameter(kParam_J, kDefaultValue_ParamJ );
	//the unlisted slots hold the old builds' default positions for Extent,
	//MaxLen, Depth, Passes and Dry/Wet, so a state saved here opens in one of
	//those sounding as it does here. Nothing here reads them.
	SetParameter(kParam_G, kDefaultValue_ParamG );
	SetParameter(1, 0.5f );
	SetParameter(2, 0.2f );
	SetParameter(3, 1.0f );
	SetParameter(4, 0.5f );

	//the channels allocate on configure(), so get that out of the render thread
	//by doing it here at a nominal sample rate. Initialize() redoes it at the
	//rate the host actually has, before anything renders.
	active = paramsFromControls();
	cfg.compute(active, 44100.0);
	chanL.configure(cfg);
	chanR.configure(cfg);
	activeRate = 0.0;             //forces updateConfig() to run once for real
	reportedLatency = cfg.latency;
	needsPrime = true;

	fpdL = 1.0; while (fpdL < 16386) fpdL = rand()*UINT32_MAX;
	fpdR = 1.0; while (fpdR < 16386) fpdR = rand()*UINT32_MAX;
         
#if AU_DEBUG_DISPATCHER
	mDebugDispatcher = new AUDebugDispatcher (this);
#endif
	
}


//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//	Declick::GetParameterValueStrings
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
ComponentResult			Declick::GetParameterValueStrings(AudioUnitScope		inScope,
                                                                AudioUnitParameterID	inParameterID,
                                                                CFArrayRef *		outStrings)
{
        
    return kAudioUnitErr_InvalidProperty;
}



//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//	Declick::GetParameterInfo
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
ComponentResult			Declick::GetParameterInfo(AudioUnitScope		inScope,
                                                        AudioUnitParameterID	inParameterID,
                                                        AudioUnitParameterInfo	&outParameterInfo )
{
	ComponentResult result = noErr;

	outParameterInfo.flags = 	kAudioUnitParameterFlag_IsWritable
						|		kAudioUnitParameterFlag_IsReadable;
    
    //Every slider is 0..1 and generic, which is the airwindows house
    //arrangement and also what keeps this format and the VST interchangeable:
    //paramsFromControls() below is the VST's, unchanged, so a setting means the
    //same thing in both. What it costs is the VST's getParameterDisplay(), so
    //Order reads 0.47 here rather than "128" - see the README table for what
    //each position maps to. IDs 1..4 and 6 are storage only: see Declick.h.
    if (inScope == kAudioUnitScope_Global) {
        switch(inParameterID)
        {
            case kParam_A:
                AUBase::FillInParameterName (outParameterInfo, kParameterAName, false);
                outParameterInfo.unit = kAudioUnitParameterUnit_Generic;
                outParameterInfo.minValue = 0.0;
                outParameterInfo.maxValue = 1.0;
                outParameterInfo.defaultValue = kDefaultValue_ParamA;
                break;
            case kParam_F:
                AUBase::FillInParameterName (outParameterInfo, kParameterFName, false);
                outParameterInfo.unit = kAudioUnitParameterUnit_Generic;
                outParameterInfo.minValue = 0.0;
                outParameterInfo.maxValue = 1.0;
                outParameterInfo.defaultValue = kDefaultValue_ParamF;
                break;
            case kParam_H:
                AUBase::FillInParameterName (outParameterInfo, kParameterHName, false);
                outParameterInfo.unit = kAudioUnitParameterUnit_Boolean;
                outParameterInfo.minValue = 0.0;
                outParameterInfo.maxValue = 1.0;
                outParameterInfo.defaultValue = kDefaultValue_ParamH;
                break;
            case kParam_I:
                AUBase::FillInParameterName (outParameterInfo, kParameterIName, false);
                outParameterInfo.unit = kAudioUnitParameterUnit_Boolean;
                outParameterInfo.minValue = 0.0;
                outParameterInfo.maxValue = 1.0;
                outParameterInfo.defaultValue = kDefaultValue_ParamI;
                break;
            case kParam_J:
                AUBase::FillInParameterName (outParameterInfo, kParameterJName, false);
                outParameterInfo.unit = kAudioUnitParameterUnit_Generic;
                outParameterInfo.minValue = 0.0;
                outParameterInfo.maxValue = 1.0;
                outParameterInfo.defaultValue = kDefaultValue_ParamJ;
                break;
			default:
                result = kAudioUnitErr_InvalidParameter;
                break;
            }
	} else {
        result = kAudioUnitErr_InvalidParameter;
    }
    


	return result;
}

//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//	Declick::GetParameterList
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//The base class lists every indexed slot, 0..9. Only five of them are
//controls; the rest are kept so that older saved states restore.
ComponentResult			Declick::GetParameterList(AudioUnitScope		inScope,
                                                        AudioUnitParameterID	*outParameterList,
                                                        UInt32			&outNumParameters)
{
	if (inScope != kAudioUnitScope_Global) {
		outNumParameters = 0;
		return noErr;
	}
	static const AudioUnitParameterID live[kNumberOfParameters] = { kParam_A, kParam_F, kParam_H, kParam_I, kParam_J };
	if (outParameterList != NULL) {
		for (UInt32 i = 0; i < kNumberOfParameters; ++i) outParameterList[i] = live[i];
	}
	outNumParameters = kNumberOfParameters;
	return noErr;
}

//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//	Declick::GetPropertyInfo
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
ComponentResult			Declick::GetPropertyInfo (AudioUnitPropertyID	inID,
                                                        AudioUnitScope		inScope,
                                                        AudioUnitElement	inElement,
                                                        UInt32 &		outDataSize,
                                                        bool &		outWritable)
{
	return AUEffectBase::GetPropertyInfo (inID, inScope, inElement, outDataSize, outWritable);
}

//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
// state that plugin supports only stereo-in/stereo-out processing
UInt32 Declick::SupportedNumChannels(const AUChannelInfo ** outInfo)
{
	if (outInfo != NULL)
	{
		static AUChannelInfo info;
		info.inChannels = 2;
		info.outChannels = 2;
		*outInfo = &info;
	}

	return 1;
}

//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//	Declick::GetProperty
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
ComponentResult			Declick::GetProperty(	AudioUnitPropertyID inID,
                                                        AudioUnitScope 		inScope,
                                                        AudioUnitElement 	inElement,
                                                        void *			outData )
{
	return AUEffectBase::GetProperty (inID, inScope, inElement, outData);
}

//	Declick::Initialize
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
ComponentResult Declick::Initialize()
{
    ComponentResult result = AUEffectBase::Initialize();
    if (result == noErr) {
        Reset(kAudioUnitScope_Global, 0);
        //An AU is told its sample rate before it renders, which a VST is not,
        //so the one allocation a rate change forces happens here rather than on
        //the first render call. From here on updateConfig() has nothing left to
        //do that needs the heap.
        updateConfig();
    }
    return result;
}

//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//	Declick::paramsFromControls
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//Sliders to core units: the core's own mapping, as the VST's and VirtualDJ's.
declick::Params Declick::paramsFromControls()
{
	const float s[declick::Params::kSliderCount] = { GetParameter( kParam_A ),
	                     GetParameter( kParam_F ) };
	return declick::Params::fromSliders(s, GetParameter( kParam_H ) >= 0.5f,
	                                       GetParameter( kParam_I ) >= 0.5f,
	                                       GetParameter( kParam_J ));
}

//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//	Declick::updateConfig
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//Called at the top of every render call, because that is how an AU finds out
//that a slider moved: by reading it and noticing.
void Declick::updateConfig()
{
	const double rate = GetSampleRate();
	const declick::Params p = paramsFromControls();
	if (!needsPrime && rate == activeRate && p == active) return;

	declick::Config next;
	next.compute(p, rate);

	//Sensitivity and Deep top-band cleaning need the same buffers, so they go
	//in live, and so does Hiss cut between two depths. Model order, Decrackle
	//and turning Hiss cut on or off resize the pipeline and cannot.
	if (!needsPrime && next.structurallyEquals(cfg)
		&& chanL.retune(next) && chanR.retune(next)) {
		cfg = next;
		active = p;
		activeRate = rate;
		return;
	}

	chanL.configure(next);
	chanR.configure(next);
	//pre-roll, so that from here on every push of n samples leaves at least n
	//ready to pull and the host's n-in-n-out contract is met without the core
	//ever having to zero-fill mid-stream
	chanL.prime();
	chanR.prime();

	cfg = next;
	active = p;
	activeRate = rate;
	needsPrime = false;

	if (next.latency != reportedLatency) {
		reportedLatency = next.latency;
		//the AU's ioChanged(): the host re-reads GetLatency() when it is told
		//the property moved. Only Model order, Decrackle and the rate get here.
		PropertyChanged(kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0);
	}
}

//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//	Declick::DeclickKernel::Reset()
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
ComponentResult		Declick::Reset(AudioUnitScope inScope, AudioUnitElement inElement)
{
	//The pipeline is holding the tail of whatever played last. Start the next
	//transport from silence instead of splicing that in. This is the AU's
	//resume(): the reconfigure and the pre-roll happen in updateConfig(), which
	//is where they can tell a live retune from a rebuild.
	needsPrime = true;

	fpdL = 1.0; while (fpdL < 16386) fpdL = rand()*UINT32_MAX;
	fpdR = 1.0; while (fpdR < 16386) fpdR = rand()*UINT32_MAX;
	return noErr;
}

//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//	Declick::ProcessBufferLists
//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
OSStatus		Declick::ProcessBufferLists(AudioUnitRenderActionFlags & ioActionFlags,
													const AudioBufferList & inBuffer,
                                                    AudioBufferList & outBuffer,
                                                    UInt32 			inFramesToProcess)
{
	Float32 * inputL = (Float32*)(inBuffer.mBuffers[0].mData);
	Float32 * inputR = (Float32*)(inBuffer.mBuffers[1].mData);
	Float32 * outputL = (Float32*)(outBuffer.mBuffers[0].mData);
	Float32 * outputR = (Float32*)(outBuffer.mBuffers[1].mData);
	UInt32 nSampleFrames = inFramesToProcess;

	//FTZ for the duration of the buffer. The AR fit and the Cholesky solve both
	//run recursions down towards zero, so this is not just a speed guard: it is
	//part of the numerical contract, and the ports only match each other while
	//they all agree about it. foo_dsp_declick holds the same guard.
	declick::scoped_flush_denormals ftz;
	updateConfig();

	//there is a whole pipeline of audio in here, so silence going in does not
	//mean silence coming out for another cfg.latency samples. Say so, or a host
	//that trusts the flag drops the tail of the last repair in every gap.
	ioActionFlags &= ~kAudioUnitRenderAction_OutputIsSilence;

	while (nSampleFrames-- > 0) {
		double inputSampleL = *inputL;
		double inputSampleR = *inputR;

		chanL.push(&inputSampleL, 1, 1);
		chanR.push(&inputSampleR, 1, 1);
		chanL.pull(&inputSampleL, 1, 1);
		chanR.pull(&inputSampleR, 1, 1);
		//non-finite input is silenced inside the core, so nothing can lodge
		//itself in the model or the noise estimate
		
		//begin 32 bit stereo floating point dither
		int expon; frexpf((float)inputSampleL, &expon);
		fpdL ^= fpdL << 13; fpdL ^= fpdL >> 17; fpdL ^= fpdL << 5;
		inputSampleL += ((double(fpdL)-uint32_t(0x7fffffff)) * 5.5e-36l * pow(2,expon+62));
		frexpf((float)inputSampleR, &expon);
		fpdR ^= fpdR << 13; fpdR ^= fpdR >> 17; fpdR ^= fpdR << 5;
		inputSampleR += ((double(fpdR)-uint32_t(0x7fffffff)) * 5.5e-36l * pow(2,expon+62));
		//end 32 bit stereo floating point dither
		
		*outputL = inputSampleL;
		*outputR = inputSampleR;
		//direct stereo out
		
		inputL += 1;
		inputR += 1;
		outputL += 1;
		outputR += 1;
	}
	return noErr;
}
