#include <JuceHeader.h>
using namespace juce;

static const char* fxName[]  = { "Reverse", "Stutter", "Echo", "Deep", "Phone" };
static const uint32 fxArgb[] = { 0xff2f6fed, 0xff12a37f, 0xffd93d7a, 0xffe8741e, 0xff8a52d6 };
struct Dab { int fx, a, b; };

class Daub : public AudioProcessor
{
public:
    CriticalSection edit;          // dry, wet, dabs
    SpinLock live;                 // shared with the audio thread
    AudioBuffer<float> dry, wet, rec;
    std::vector<Dab> dabs;
    double rate = 44100, hostRate = 44100, pos = 0;
    int recPos = 0;
    std::atomic<bool> recording { false }, playing { false };
    std::atomic<double> bpm { 120 };

    Daub() : AudioProcessor (BusesProperties().withInput ("In", AudioChannelSet::stereo())
                                              .withOutput ("Out", AudioChannelSet::stereo())) {}
    void prepareToPlay (double sr, int) override
    {
        const SpinLock::ScopedLockType l (live);
        recording = false; hostRate = sr;
        rec.setSize (2, (int) (sr * 60));   // 60 second limit
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& b) const override
    {
        auto o = b.getMainOutputChannelSet();
        return o == b.getMainInputChannelSet() && (o == AudioChannelSet::mono() || o == AudioChannelSet::stereo());
    }
    void processBlock (AudioBuffer<float>& buf, MidiBuffer&) override
    {
        if (auto* head = getPlayHead())
            if (auto p = head->getPosition())
                if (auto t = p->getBpm()) bpm = *t;

        const SpinLock::ScopedTryLockType l (live);
        if (! l.isLocked()) return;
        const int n = buf.getNumSamples(), chans = buf.getNumChannels();
        if (recording)
        {
            const int m = jmin (n, rec.getNumSamples() - recPos);
            for (int c = 0; c < 2; ++c)
                rec.copyFrom (c, recPos, buf, jmin (c, chans - 1), 0, m);
            recPos += m;
            if (m < n) recording = false;
        }
        else if (playing)
        {
            buf.clear();
            for (int i = 0; i < n; ++i, pos += rate / hostRate)
            {
                const int j = (int) pos;
                if (j >= wet.getNumSamples() - 1) { playing = false; pos = 0; break; }
                const float f = (float) (pos - j);
                for (int c = 0; c < chans; ++c)
                    buf.setSample (c, i, wet.getSample (c, j) * (1 - f) + wet.getSample (c, j + 1) * f);
            }
        }
    }

    void render()
    {
        const ScopedLock e (edit);
        AudioBuffer<float> out;
        out.makeCopyOf (dry);
        const int len = out.getNumSamples(), beat = (int) (rate * 60.0 / bpm.load());
        for (auto d : dabs)
        {
            AudioBuffer<float> src;
            src.makeCopyOf (out);
            const int a = jlimit (0, len, d.a), b = jlimit (a, len, d.b);
            const int fade = jmax (1, (int) (rate * .005));
            for (int c = 0; c < out.getNumChannels(); ++c)
            {
                auto* s = src.getReadPointer (c);
                auto* o = out.getWritePointer (c);
                float lo = 0, low2 = 0;
                for (int i = a; i < b; ++i)
                {
                    const int n = i - a;
                    const float mix = jmin (1.0f, n / (float) fade, (b - 1 - i) / (float) fade);
                    float y = s[i];
                    if (d.fx == 0) y = s[b - 1 - n];
                    if (d.fx == 1) y = s[a + n % jmax (1, beat / 4)];
                    if (d.fx == 2)
                    {
                        float g = .5f * mix;
                        for (int k = 1; k <= 4; ++k, g *= .55f)
                        {
                            const int t = i + k * (beat * 3 / 4);
                            if (t < len) o[t] += s[i] * g;
                        }
                        continue;
                    }
                    if (d.fx == 3)   // two overlapping grains, pitched down
                    {
                        const int G = jmax (2, (int) (rate * .06));
                        y = 0;
                        for (int k = 0; k < 2; ++k)
                        {
                            const int p = (n + k * G / 2) % G;
                            const int r = jlimit (a, b - 1, i - p + (int) (p * .7f));
                            y += s[r] * (.5f - .5f * std::cos (MathConstants<float>::twoPi * p / G));
                        }
                    }
                    if (d.fx == 4)
                    {
                        lo   += (float) (1 - std::exp (-2500.0 / rate)) * (s[i] - lo);
                        low2 += (float) (1 - std::exp (-18000.0 / rate)) * (s[i] - lo - low2);
                        y = std::tanh (low2 * 4) * .5f;
                    }
                    o[i] = s[i] + (y - s[i]) * mix;
                }
            }
        }
        const SpinLock::ScopedLockType l (live);
        std::swap (wet, out);
    }

    void startRecording()
    {
        const SpinLock::ScopedLockType l (live);
        playing = false; recPos = 0; recording = true;
    }
    void finishRecording()
    {
        const ScopedLock e (edit);
        {
            const SpinLock::ScopedLockType l (live);
            recording = false;
            if (recPos == 0) return;
            dry.setSize (2, recPos);
            for (int c = 0; c < 2; ++c) dry.copyFrom (c, 0, rec, c, 0, recPos);
            rate = hostRate; recPos = 0; pos = 0; dabs.clear();
        }
        render();
    }

    void getStateInformation (MemoryBlock& dest) override
    {
        const ScopedLock e (edit);
        MemoryBlock audio;
        if (dry.getNumSamples() > 0)
        {
            FlacAudioFormat flac;
            std::unique_ptr<AudioFormatWriter> w (flac.createWriterFor (new MemoryOutputStream (audio, false), rate, 2, 24, {}, 0));
            if (w != nullptr) w->writeFromAudioSampleBuffer (dry, 0, dry.getNumSamples());
        }
        MemoryOutputStream o (dest, false);
        o.writeInt ((int) dabs.size());
        for (auto d : dabs) { o.writeInt (d.fx); o.writeInt (d.a); o.writeInt (d.b); }
        o << audio;
    }
    void setStateInformation (const void* data, int size) override
    {
        const ScopedLock e (edit);
        MemoryInputStream in (data, (size_t) size, false);
        std::vector<Dab> loaded;
        for (int i = in.readInt(); i > 0 && ! in.isExhausted(); --i)
        {
            Dab d; d.fx = in.readInt(); d.a = in.readInt(); d.b = in.readInt();
            loaded.push_back (d);
        }
        MemoryBlock audio;
        in.readIntoMemoryBlock (audio);
        FlacAudioFormat flac;
        std::unique_ptr<AudioFormatReader> r (flac.createReaderFor (new MemoryInputStream (audio, true), true));
        if (r == nullptr) return;
        {
            const SpinLock::ScopedLockType l (live);
            rate = r->sampleRate; pos = 0; playing = false;
        }
        dry.setSize (2, (int) r->lengthInSamples);
        r->read (&dry, 0, dry.getNumSamples(), 0, true, true);
        dabs = loaded;
        render();
    }

    File exportWav()
    {
        const ScopedLock e (edit);
        if (wet.getNumSamples() == 0) return {};
        auto dir = File::getSpecialLocation (File::userDocumentsDirectory).getChildFile ("VocalDaub");
        dir.createDirectory();
        auto file = dir.getNonexistentChildFile ("daub", ".wav");
        WavAudioFormat wav;
        if (auto stream = file.createOutputStream())
            if (auto* w = wav.createWriterFor (stream.get(), rate, 2, 24, {}, 0))
            {
                stream.release();
                std::unique_ptr<AudioFormatWriter> owned (w);
                owned->writeFromAudioSampleBuffer (wet, 0, wet.getNumSamples());
            }
        return file;
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "VocalDaub"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}
};

class Editor : public AudioProcessorEditor, private Timer
{
    Daub& p;
    TextButton brush[5], rec { "Record" }, play { "Play" }, undo { "Undo" }, clear { "Clear" }, drag { "Drag WAV out" };
    Rectangle<int> wave { 20, 70, 720, 240 };
    int fx = 0, from = -1, to = -1;
    bool dragging = false;

    struct DragHandle : MouseListener
    {
        Editor& e;
        DragHandle (Editor& ed) : e (ed) {}
        void mouseDrag (const MouseEvent&) override
        {
            if (e.dragging) return;
            auto f = e.p.exportWav();
            if (f.existsAsFile())
            {
                e.dragging = true;
                DragAndDropContainer::performExternalDragAndDropOfFiles ({ f.getFullPathName() }, false, &e.drag);
            }
        }
        void mouseUp (const MouseEvent&) override { e.dragging = false; }
    } handle { *this };

public:
    Editor (Daub& d) : AudioProcessorEditor (d), p (d)
    {
        for (int i = 0; i < 5; ++i)
        {
            auto& b = brush[i];
            b.setButtonText (fxName[i]);
            b.setClickingTogglesState (true);
            b.setRadioGroupId (1);
            b.setColour (TextButton::buttonColourId, Colour (fxArgb[i]).withAlpha (.35f));
            b.setColour (TextButton::buttonOnColourId, Colour (fxArgb[i]));
            b.setColour (TextButton::textColourOffId, Colours::black);
            b.onClick = [this, i] { fx = i; };
            addAndMakeVisible (b);
            b.setBounds (20 + i * 146, 18, 136, 36);
        }
        brush[0].setToggleState (true, dontSendNotification);
        int x = 20;
        for (auto* b : { &rec, &play, &undo, &clear, &drag })
        {
            addAndMakeVisible (b);
            b->setBounds (x, 328, 136, 34);
            x += 146;
        }
        rec.onClick = [this] { if (p.recording) p.finishRecording(); else p.startRecording(); };
        play.onClick = [this]
        {
            const SpinLock::ScopedLockType l (p.live);
            p.pos = 0; p.playing = ! p.playing;
        };
        undo.onClick = [this] { const ScopedLock e (p.edit); if (! p.dabs.empty()) p.dabs.pop_back(); p.render(); };
        clear.onClick = [this] { const ScopedLock e (p.edit); p.dabs.clear(); p.render(); };
        drag.addMouseListener (&handle, false);
        setSize (760, 380);
        startTimerHz (30);
    }
    ~Editor() override { drag.removeMouseListener (&handle); }

    void timerCallback() override
    {
        // finish if the 60 s limit stopped the recording
        if (! p.recording && p.recPos > 0) p.finishRecording();
        rec.setButtonText (p.recording ? "Stop" : "Record");
        play.setButtonText (p.playing ? "Stop playback" : "Play");
        repaint();
    }
    int sampleAt (int x, int len) const
    {
        return (int) (jlimit (0.0, 1.0, (x - wave.getX()) / (double) wave.getWidth()) * len);
    }
    void mouseDown (const MouseEvent& e) override { if (wave.contains (e.getPosition())) from = to = e.x; }
    void mouseDrag (const MouseEvent& e) override { if (from >= 0) to = e.x; }
    void mouseUp (const MouseEvent&) override
    {
        if (from < 0) return;
        const ScopedLock l (p.edit);
        const int len = p.dry.getNumSamples();
        if (len > 0 && std::abs (to - from) > 3)
        {
            p.dabs.push_back ({ fx, sampleAt (jmin (from, to), len), sampleAt (jmax (from, to), len) });
            p.render();
        }
        from = -1;
    }
    void paint (Graphics& g) override
    {
        g.fillAll (Colour (0xfff4efe4));
        g.setColour (Colours::white);
        g.fillRoundedRectangle (wave.toFloat(), 10);
        const ScopedLock l (p.edit);
        const int len = p.wet.getNumSamples();
        const float w = (float) wave.getWidth();
        if (len > 0 && ! p.recording)
        {
            for (auto d : p.dabs)
            {
                g.setColour (Colour (fxArgb[jlimit (0, 4, d.fx)]).withAlpha (.35f));
                g.fillRect (wave.getX() + w * d.a / len, (float) wave.getY(), w * (d.b - d.a) / len, (float) wave.getHeight());
            }
            g.setColour (Colour (0xff222222));
            for (int x = 0; x < wave.getWidth(); ++x)
            {
                const int a = (int) ((int64) x * len / wave.getWidth());
                const int n = jmin (len - a, jmax (1, len / wave.getWidth()));
                const float m = jmin (1.0f, p.wet.getMagnitude (a, n)) * wave.getHeight() * .46f;
                g.drawVerticalLine (wave.getX() + x, wave.getCentreY() - m, wave.getCentreY() + m + 1);
            }
            if (p.playing)
            {
                g.setColour (Colours::red);
                g.fillRect (wave.getX() + w * (float) (p.pos / len), (float) wave.getY(), 2.0f, (float) wave.getHeight());
            }
        }
        else
        {
            g.setColour (Colours::black);
            g.drawText (p.recording ? "Recording... press play in FL Studio, then Stop here"
                                    : "Press Record, then play your vocal", wave, Justification::centred);
        }
        if (from >= 0)
        {
            g.setColour (Colour (fxArgb[fx]).withAlpha (.5f));
            g.fillRect (jmin (from, to), wave.getY(), std::abs (to - from), wave.getHeight());
        }
    }
};

AudioProcessorEditor* Daub::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Daub(); }
