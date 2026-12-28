#include <JuceHeader.h>
using Buffer = juce::AudioBuffer<float>;
struct Sample { Buffer audio; double rate = 44100.0; };
using SamplePtr = std::shared_ptr<Sample>;
static const juce::StringArray stemNames { "full", "vocals", "drums", "bass", "other" };

static SamplePtr readFile (const juce::File& f)
{
    juce::AudioFormatManager fm; fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> r (fm.createReaderFor (f));
    if (r == nullptr || r->lengthInSamples < 16) return {};
    auto s = std::make_shared<Sample>();
    s->rate = r->sampleRate;
    const int n = (int) juce::jmin (r->lengthInSamples, (juce::int64) (r->sampleRate * 600));
    s->audio.setSize (2, n);
    r->read (&s->audio, 0, n, 0, true, true);
    return s;
}

struct Chain { float low = 0, mid = 0, high = 0, ratio = 2, threshold = -18, reverb = 0.1f; bool ready = false; };

// Estimates a vocal chain from an isolated vocal. These are heuristics, not the original settings.
static Chain analyse (const Sample& s)
{
    Chain c;
    const float* x = s.audio.getReadPointer (0);
    const int n = s.audio.getNumSamples(), block = juce::jmax (1, (int) (s.rate * 0.05));
    juce::IIRFilter lp, hp;
    lp.setCoefficients (juce::IIRCoefficients::makeLowPass (s.rate, 250.0));
    hp.setCoefficients (juce::IIRCoefficients::makeHighPass (s.rate, 5000.0));
    double eLow = 0, eHigh = 0, eAll = 0; float peak = 0;
    int active = 0, tail = 0, blocks = 0;
    for (int start = 0; start + block <= n; start += block)
    {
        double l = 0, h = 0, a = 0; float p = 0;
        for (int i = start; i < start + block; ++i)
        {
            const float v = x[i], lo = lp.processSingleSampleRaw (v), hi = hp.processSingleSampleRaw (v);
            l += lo * lo; h += hi * hi; a += v * v; p = juce::jmax (p, std::abs (v));
        }
        const float db = juce::Decibels::gainToDecibels ((float) std::sqrt (a / block));
        ++blocks;
        if (db > -35) { eLow += l; eHigh += h; eAll += a; ++active; peak = juce::jmax (peak, p); }
        else if (db > -55) ++tail;
    }
    if (active == 0 || eAll <= 0) return c;
    auto rel = [eAll] (double e) { return (float) (10.0 * std::log10 (e / eAll + 1.0e-9)); };
    const float rms = juce::Decibels::gainToDecibels ((float) std::sqrt (eAll / (active * block)));
    c.low  = juce::jlimit (-6.0f, 6.0f, (rel (eLow) + 9.0f) * 0.5f);
    c.high = juce::jlimit (-6.0f, 6.0f, (rel (eHigh) + 18.0f) * 0.5f);
    c.ratio = juce::jlimit (1.5f, 8.0f, 24.0f - juce::Decibels::gainToDecibels (peak) + rms);
    c.threshold = rms - 2.0f;
    c.reverb = juce::jlimit (0.0f, 0.4f, (float) tail / (float) juce::jmax (1, blocks));
    c.ready = true;
    return c;
}

class Akeba : public juce::AudioProcessor, private juce::Thread
{
public:
    Akeba() : AudioProcessor (BusesProperties().withInput ("Vocal In", juce::AudioChannelSet::stereo(), false)
                                               .withOutput ("Out", juce::AudioChannelSet::stereo(), true)),
              Thread ("stems")
    {
        addParameter (amount = new juce::AudioParameterFloat ({ "amount", 1 }, "Chain amount", 0.0f, 1.0f, 1.0f));
    }
    ~Akeba() override { stopThread (10000); }

    // ---- files and stems (message thread) ----
    bool load (const juce::File& f)
    {
        if (isThreadRunning()) { setStatus ("Wait for the split to finish."); return false; }
        auto s = readFile (f);
        if (s == nullptr) { setStatus ("Couldn't read that file. Try WAV, AIFF, FLAC or MP3."); return false; }
        const juce::ScopedLock sl (dataLock);
        file = f;
        for (auto& st : stems) st = {};
        stems[0] = s;
        select (0);
        setStatus ("Loaded " + f.getFileName());
        return true;
    }
    void select (int i)
    {
        const juce::ScopedLock sl (dataLock);
        if (stems[i] == nullptr) { setStatus ("Split stems first."); return; }
        SamplePtr old;
        { const juce::SpinLock::ScopedLockType a (audioLock); old = current; current = stems[i]; pos = -1; }
        selected = i;
    }
    void split() { if (file.existsAsFile() && ! isThreadRunning()) startThread(); else setStatus ("Load a song first."); }
    void match()
    {
        const juce::ScopedLock sl (dataLock);
        if (stems[1] == nullptr) { setStatus ("Split stems first so there's a vocal to analyse."); return; }
        auto c = analyse (*stems[1]);
        { const juce::SpinLock::ScopedLockType a (audioLock); chain = c; }
        setStatus (c.ready ? juce::String::formatted ("Estimated: low %.1f dB, high %.1f dB, ratio %.1f:1, reverb %d%%",
                                                     c.low, c.high, c.ratio, (int) (c.reverb * 100))
                           : juce::String ("No vocal found in this song."));
    }
    // Writes the estimate as settings to dial into FL Studio stock plugins (not an .fst preset).
    void exportFL()
    {
        const juce::ScopedLock sl (dataLock);
        if (! chain.ready) { setStatus ("Match the vocal chain first."); return; }
        const float a = amount->get(), ratio = 1.0f + (chain.ratio - 1.0f) * a;
        const float makeup = juce::jlimit (0.0f, 12.0f, -chain.threshold * (1.0f - 1.0f / ratio) * 0.3f);
        juce::String t;
        t << "Akeba vocal chain for FL Studio (estimated)\n\n"
          << "Slot 1: Fruity Parametric EQ 2\n"
          << "  Band 1: high pass, 80 Hz\n"
          << "  Band 2: low shelf, 250 Hz, " << juce::String (chain.low * a, 1) << " dB\n"
          << "  Band 6: high shelf, 5000 Hz, " << juce::String (chain.high * a, 1) << " dB\n\n"
          << "Slot 2: Fruity Compressor\n"
          << "  Threshold " << juce::String (chain.threshold, 1) << " dB, ratio " << juce::String (ratio, 1) << ":1\n"
          << "  Attack 5 ms, release 90 ms, gain " << juce::String (makeup, 1) << " dB\n\n"
          << "Slot 3: Fruity Reeverb 2\n"
          << "  Decay about 1.2 s, dry 100%, wet " << juce::roundToInt (chain.reverb * a * 100.0f) << "%\n";
        auto out = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory)
                       .getNonexistentChildFile (file.getFileNameWithoutExtension() + " vocal chain", ".txt");
        if (out.replaceWithText (t)) { out.revealToUser(); setStatus ("Saved " + out.getFileName()); }
        else setStatus ("Couldn't save to your Documents folder.");
    }
    SamplePtr shown() { const juce::ScopedLock sl (dataLock); return stems[selected]; }
    juce::String status() { const juce::ScopedLock sl (dataLock); return message; }
    void setStatus (const juce::String& m) { const juce::ScopedLock sl (dataLock); message = m; }
    std::atomic<int> padRequest { -1 };
    juce::AudioParameterFloat* amount;
    juce::String demucs { "demucs" };

    // ---- audio ----
    void prepareToPlay (double sr, int blockSize) override
    {
        rate = sr;
        juce::dsp::ProcessSpec spec { sr, (juce::uint32) blockSize, 2 };
        comp.prepare (spec); reverb.prepare (spec);
        comp.setAttack (5.0f); comp.setRelease (90.0f);
        for (auto& f : eq) f.reset();
        wet.setSize (2, blockSize);
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        return l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo()
            && (l.getMainInputChannelSet().isDisabled() || l.getMainInputChannelSet() == juce::AudioChannelSet::stereo());
    }
    void processBlock (Buffer& out, juce::MidiBuffer& midi) override
    {
        juce::ScopedNoDenormals nd;
        const int n = out.getNumSamples();
        const juce::SpinLock::ScopedTryLockType lock (audioLock);
        if (! lock.isLocked() || n > wet.getNumSamples()) { out.clear(); return; }

        // Vocal chain runs on the input; the sampler is added after it.
        const bool hasInput = getTotalNumInputChannels() >= 2;
        if (! hasInput) out.clear();
        else if (chain.ready) processChain (out, n);

        const int pad = padRequest.exchange (-1);
        if (pad >= 0) trigger (pad);
        int from = 0;
        for (const auto m : midi)
        {
            const int at = juce::jlimit (0, n, m.samplePosition);
            render (out, from, at); from = at;
            const auto msg = m.getMessage();
            const int slice = msg.getNoteNumber() - 36;
            if (msg.isNoteOn() && slice >= 0 && slice < 16) trigger (slice);
            else if (msg.isNoteOff() && slice == playing) pos = -1;
        }
        render (out, from, n);
    }

    // ---- state ----
    void getStateInformation (juce::MemoryBlock& d) override
    {
        const juce::ScopedLock sl (dataLock);
        juce::XmlElement x ("akeba");
        x.setAttribute ("file", file.getFullPathName()); x.setAttribute ("demucs", demucs);
        x.setAttribute ("amount", (double) amount->get()); x.setAttribute ("ready", chain.ready);
        x.setAttribute ("low", chain.low); x.setAttribute ("high", chain.high); x.setAttribute ("ratio", chain.ratio);
        x.setAttribute ("thr", chain.threshold); x.setAttribute ("rev", chain.reverb);
        copyXmlToBinary (x, d);
    }
    void setStateInformation (const void* d, int size) override
    {
        auto x = getXmlFromBinary (d, size);
        if (x == nullptr) return;
        demucs = x->getStringAttribute ("demucs", "demucs");
        *amount = (float) x->getDoubleAttribute ("amount", 1.0);
        Chain c;
        c.ready = x->getBoolAttribute ("ready"); c.low = (float) x->getDoubleAttribute ("low");
        c.high = (float) x->getDoubleAttribute ("high"); c.ratio = (float) x->getDoubleAttribute ("ratio", 2);
        c.threshold = (float) x->getDoubleAttribute ("thr", -18); c.reverb = (float) x->getDoubleAttribute ("rev");
        { const juce::SpinLock::ScopedLockType a (audioLock); chain = c; }
        const auto path = x->getStringAttribute ("file");
        if (juce::File::isAbsolutePath (path) && juce::File (path).existsAsFile()) load (juce::File (path));
    }

    const juce::String getName() const override { return "Akeba"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 3.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

private:
    void trigger (int slice)
    {
        if (current == nullptr) return;
        const double len = current->audio.getNumSamples() / 16.0;
        playing = slice; pos = slice * len; end = pos + len;
    }
    void render (Buffer& out, int from, int to)
    {
        if (current == nullptr || pos < 0) return;
        const auto& a = current->audio;
        const double step = current->rate / rate;
        for (int i = from; i < to && pos >= 0; ++i)
        {
            const int k = (int) pos;
            if (k + 1 >= a.getNumSamples() || pos >= end) { pos = -1; break; }
            const float t = (float) (pos - k), fade = (float) juce::jmin (1.0, (end - pos) / 256.0);
            for (int ch = 0; ch < 2; ++ch)
                out.addSample (ch, i, fade * (a.getSample (ch, k) * (1 - t) + a.getSample (ch, k + 1) * t));
            pos += step;
        }
    }
    void processChain (Buffer& b, int n)
    {
        const float amt = amount->get();
        using C = juce::IIRCoefficients;
        const auto lo = C::makeLowShelf (rate, 250.0, 0.7, juce::Decibels::decibelsToGain (chain.low * amt));
        const auto hi = C::makeHighShelf (rate, 5000.0, 0.7, juce::Decibels::decibelsToGain (chain.high * amt));
        for (int ch = 0; ch < 2; ++ch)
        {
            eq[ch].setCoefficients (lo); eq[ch + 2].setCoefficients (hi);
            eq[ch].processSamples (b.getWritePointer (ch), n);
            eq[ch + 2].processSamples (b.getWritePointer (ch), n);
        }
        juce::dsp::AudioBlock<float> block (b);
        auto sub = block.getSubBlock (0, (size_t) n);
        juce::dsp::ProcessContextReplacing<float> ctx (sub);
        comp.setThreshold (chain.threshold); comp.setRatio (1.0f + (chain.ratio - 1.0f) * amt);
        comp.process (ctx);
        juce::dsp::Reverb::Parameters p;
        p.wetLevel = chain.reverb * amt; p.dryLevel = 1.0f - p.wetLevel * 0.5f; p.roomSize = 0.4f;
        reverb.setParameters (p); reverb.process (ctx);
    }
    void run() override
    {
        setStatus ("Splitting stems. This can take a few minutes.");
        juce::File source; { const juce::ScopedLock sl (dataLock); source = file; }
        auto dir = juce::File::getSpecialLocation (juce::File::userMusicDirectory)
                       .getChildFile ("Akeba Stems").getChildFile (juce::String (source.getFullPathName().hashCode64()));
        juce::ChildProcess p;
        if (! p.start (juce::StringArray { demucs, "-n", "htdemucs", "-o", dir.getFullPathName(), source.getFullPathName() }))
            return setStatus ("Demucs didn't start. Set its location with the Find Demucs button.");
        char buf[512];
        while (p.isRunning())
        {
            if (threadShouldExit()) { p.kill(); return; }
            if (p.readProcessOutput (buf, sizeof (buf)) <= 0) wait (100);
        }
        const auto out = dir.getChildFile ("htdemucs").getChildFile (source.getFileNameWithoutExtension());
        SamplePtr found[4];
        for (int i = 0; i < 4; ++i)
            if ((found[i] = readFile (out.getChildFile (stemNames[i + 1] + ".wav"))) == nullptr)
                return setStatus ("Splitting failed. Check that Demucs works in a terminal.");
        const juce::ScopedLock sl (dataLock);
        for (int i = 0; i < 4; ++i) stems[i + 1] = found[i];
        setStatus ("Stems ready.");
    }

    juce::CriticalSection dataLock;
    juce::SpinLock audioLock;
    juce::File file;
    SamplePtr stems[5], current;
    int selected = 0, playing = -1;
    double pos = -1, end = 0, rate = 44100;
    Chain chain;
    juce::String message { "Drop a song here to start." };
    juce::IIRFilter eq[4];
    juce::dsp::Compressor<float> comp;
    juce::dsp::Reverb reverb;
    Buffer wet;
};

class Editor : public juce::AudioProcessorEditor, public juce::FileDragAndDropTarget, private juce::Timer
{
public:
    explicit Editor (Akeba& a) : AudioProcessorEditor (a), proc (a)
    {
        for (auto* b : { &loadB, &splitB, &matchB, &findB, &exportB })
        {
            addAndMakeVisible (b);
            b->setColour (juce::TextButton::buttonColourId, juce::Colour (0xff4b3570));
        }
        addAndMakeVisible (stemBox); addAndMakeVisible (amt);
        stemBox.addItemList (stemNames, 1); stemBox.setSelectedId (1);
        stemBox.onChange = [this] { proc.select (stemBox.getSelectedId() - 1); };
        amt.setRange (0.0, 1.0); amt.setValue (proc.amount->get()); amt.setTextValueSuffix (" chain");
        amt.setNumDecimalPlacesToDisplay (2);
        amt.onValueChange = [this] { *proc.amount = (float) amt.getValue(); };
        loadB.onClick = [this] { choose (false); };
        findB.onClick = [this] { choose (true); };
        splitB.onClick = [this] { proc.split(); };
        matchB.onClick = [this] { proc.match(); };
        exportB.onClick = [this] { proc.exportFL(); };
        setSize (720, 380);
        startTimerHz (10);
    }
    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff261b38));
        g.setColour (juce::Colour (0xffe9e4f2));
        g.setFont (juce::Font (juce::FontOptions (30.0f, juce::Font::bold)));
        g.drawText ("Akeba", 16, 10, 200, 36, juce::Justification::left);
        g.setFont (juce::Font (juce::FontOptions (15.0f)));
        g.drawText (proc.status(), 16, 342, 688, 24, juce::Justification::left);
        g.setColour (juce::Colour (0xff1a1228)); g.fillRect (wave);
        if (auto s = proc.shown())
        {
            const int n = s->audio.getNumSamples(), step = juce::jmax (1, n / wave.getWidth());
            g.setColour (juce::Colour (0xffb59be0));
            for (int x = 0; x < wave.getWidth(); ++x)
            {
                const int start = (int) ((juce::int64) x * n / wave.getWidth());
                const float m = s->audio.getMagnitude (0, start, juce::jmin (step, n - start)) * wave.getHeight() * 0.5f;
                g.drawVerticalLine (wave.getX() + x, wave.getCentreY() - m, wave.getCentreY() + m + 1);
            }
            g.setColour (juce::Colour (0xfff2a35e));
            for (int i = 1; i < 16; ++i)
                g.drawVerticalLine (wave.getX() + i * wave.getWidth() / 16, (float) wave.getY(), (float) wave.getBottom());
        }
    }
    void resized() override
    {
        loadB.setBounds (16, 56, 110, 30); splitB.setBounds (134, 56, 110, 30);
        stemBox.setBounds (252, 56, 110, 30); findB.setBounds (594, 56, 110, 30);
        matchB.setBounds (16, 300, 160, 30); amt.setBounds (190, 300, 370, 30); exportB.setBounds (574, 300, 130, 30);
    }
    void mouseDown (const juce::MouseEvent& e) override
    {
        if (wave.contains (e.getPosition()))
            proc.padRequest = juce::jlimit (0, 15, (e.x - wave.getX()) * 16 / wave.getWidth());
    }
    bool isInterestedInFileDrag (const juce::StringArray&) override { return true; }
    void filesDropped (const juce::StringArray& f, int, int) override
    {
        if (proc.load (juce::File (f[0]))) stemBox.setSelectedId (1);
    }
private:
    void choose (bool forDemucs)
    {
        chooser = std::make_unique<juce::FileChooser> (forDemucs ? "Find the demucs program" : "Load a song");
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
            [this, forDemucs] (const juce::FileChooser& c)
            {
                const auto f = c.getResult();
                if (f == juce::File()) return;
                if (forDemucs) proc.demucs = f.getFullPathName();
                else if (proc.load (f)) stemBox.setSelectedId (1);
            });
    }
    void timerCallback() override { repaint(); }
    Akeba& proc;
    juce::TextButton loadB { "Load song" }, splitB { "Split stems" }, matchB { "Match vocal chain" }, findB { "Find Demucs" }, exportB { "Export for FL" };
    juce::ComboBox stemBox;
    juce::Slider amt;
    std::unique_ptr<juce::FileChooser> chooser;
    const juce::Rectangle<int> wave { 16, 96, 688, 190 };
};

juce::AudioProcessorEditor* Akeba::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Akeba(); }
