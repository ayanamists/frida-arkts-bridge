rpc.exports = {
  async run() {
    const policy = Process.codeSigningPolicy;
    if (policy !== 'required')
      throw new Error(`Expected required code signing, got ${policy}`);
    const status = File.readAllText('/proc/self/status');
    if (!/^TracerPid:[ \t]*0$/m.test(status))
      throw new Error('Expected Gadget to run without an attached native debugger');
    if (!ArkTS.available)
      throw new Error('Expected ArkTS bridge to be available');

    try {
      return await ArkTS.perform(async ark => {
        const objects = await ark.choose('Counter');
        if (objects.length !== 1)
          throw new Error(`Expected one Counter, found ${objects.length}`);
        const [counter] = objects;
        const { members } = await counter.$inspect();
        const value = members.find(member => member.name === 'value' && member.declaringDepth === 0);
        if (typeof value?.value !== 'number' || !members.some(member => member.name === 'add' && member.kind === 'method'))
          throw new Error('Counter inspection is missing the value field or add method');
        const before = value.value;
        const after = await counter.add(2);
        if (after !== before + 2 || await counter.read() !== after)
          throw new Error('Counter.add did not update the ArkTS instance');
        return { policy, before, after };
      });
    } finally {
      ArkTS.close();
    }
  }
};
