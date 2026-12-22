// Test-only observer. The upstream harness drives every note edge and renders all PCM.
#include "tools/SynthMarkCommand.cpp"

class Capture final : public ChangingVoiceHarness {
public:
    using ChangingVoiceHarness::ChangingVoiceHarness;
    FILE *tape = nullptr;
    Result onRenderAudio(float *pcm, int32_t n) override {
        auto result = ChangingVoiceHarness::onRenderAudio(pcm, n);
        if (result == Result::Continue) {
            uint32_t header[] = {uint32_t(mSynth.getActiveVoiceCount()), uint32_t(mAreNotesOn)};
            if (fwrite(header, 4, 2, tape) != 2 || fwrite(pcm, 8, n, tape) != size_t(n)) abort();
        }
        return result;
    }
};

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    LogTool log;
    VirtualAudioSink sink(log);
    SynthMarkResult result;
    Capture probe(&sink, &result, log);
    probe.tape = fopen(argv[1], "wb");
    if (!probe.tape) return 1;
    sink.setSchedFifoEnabled(false);
    sink.setDefaultBufferSizeInBursts(2);
    probe.setThreadType(HostThreadFactory::ThreadType::Default);
    probe.setNumVoices(8);
    probe.setNumVoicesHigh(16);
    probe.setVoicesMode(VOICES_SWITCH);
    int status = probe.runTest(48000, 240, 6);
    return fclose(probe.tape) || status;
}
