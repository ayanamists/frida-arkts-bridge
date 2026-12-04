import { Connection } from '../lib/connection.js';
import type { BridgeError } from '../lib/errors.js';

rpc.exports.arkts = (generation) =>
  ArkTS.perform(async (bridge) => {
    const results: Record<string, unknown>[] = [];
    function assert(value: unknown, message: string): asserts value {
      if (!value) throw new Error(message);
    }
    function equal(actual: unknown, expected: unknown, label: string) {
      assert(JSON.stringify(actual) === JSON.stringify(expected), `${label}: ${JSON.stringify(actual)}`);
      results.push({ label, result: actual });
    }
    const capabilities = await bridge.capabilities();
    equal(capabilities.activeSessions, 1, 'previous script session disposed');
    equal(capabilities.observation, false, 'observation is not advertised');
    const methods = await bridge.enumerateMethods();
    equal(methods.length, 13, 'registered method count');
    assert(new Set(methods.map((m) => m.id)).size === methods.length, 'method identities are unique');
    assert(
      methods.every((m) => m.source === 'app-registration'),
      'discovery source must be explicit',
    );
    function method(root: string, name: string) {
      const candidates = methods.filter((m) => m.root === root && m.name === name);
      assert(candidates.length === 1, `ambiguous method ${root}/${name}`);
      return candidates[0].id;
    }
    async function call(root: string, name: string, args: unknown[], expected: unknown) {
      const id = method(root, name);
      equal(await bridge.invoke(id, args), expected, id);
      const thread = bridge.lastExecution;
      assert(thread, 'Missing execution details');
      assert(
        thread.registrationThread === thread.executionThread,
        'method ran off its ArkTS registration thread',
      );
      assert(
        thread.originThread !== thread.executionThread,
        'Gadget and ArkTS execution threads must be distinct',
      );
      results[results.length - 1].threads = thread;
    }
    await call('fixture.math', 'add', [1.25, 2.5], 3.75);
    await call('fixture.math', 'multiply', [-3, 7], -21);
    await call('fixture.math', 'echo', ['鸿蒙🌟\u0000bridge'], 'static:鸿蒙🌟\u0000bridge');
    await call('fixture.math', 'invert', [true], false);
    await call('fixture.counterA', 'current', [], generation === 0 ? 10 : 7);
    await call('fixture.counterA', 'reset', [], null);
    await call('fixture.counterA', 'add', [7], 7);
    await call('fixture.counterA', 'current', [], 7);
    await call('fixture.counterB', 'current', [], 100);
    await call('fixture.counterB', 'add', [5], 105);
    await call('fixture.counterB', 'add', [-5], 100);
    await call('fixture.counterA', 'echo', ['你好'], 'A:你好');
    await call('fixture.counterB', 'echo', ['你好'], 'B:你好');
    await call('fixture.counterA', 'acceptNull', [null], null);
    async function error(methodId: string, args: unknown[], code: string, expectedMessage?: string) {
      let caught: BridgeError | undefined;
      try {
        await bridge.invoke(methodId, args);
      } catch (error) {
        caught = error as BridgeError;
      }
      assert(caught && caught.code === code, `Expected ${code}, got ${caught}`);
      if (expectedMessage)
        assert(caught.message.includes(expectedMessage), 'ArkTS exception message was lost');
      results.push({ label: methodId, error: { code: caught.code, message: caught.message } });
    }
    await error('missing::method()', [], 'METHOD_NOT_FOUND');
    await error(method('fixture.math', 'add'), [1], 'ARGUMENT_MISMATCH');
    await error(method('fixture.math', 'add'), ['1', 2], 'ARGUMENT_MISMATCH');
    await error(method('fixture.math', 'add'), [NaN, 2], 'ARGUMENT_MISMATCH');
    await error(method('fixture.math', 'add'), [-0, 2], 'ARGUMENT_MISMATCH');
    await error(method('fixture.math', 'multiply'), [0, -1], 'RETURN_TYPE_MISMATCH');
    await error(method('fixture.counterA', 'acceptNull'), [undefined], 'ARGUMENT_MISMATCH');
    await error(method('fixture.math', 'fail'), ['expected'], 'ARKTS_EXCEPTION', 'fixture:expected');
    // A method exception must not remain pending in ArkTS or poison later calls.
    await call('fixture.math', 'add', [20, 22], 42);
    const batch = await Promise.all(
      Array.from({ length: 24 }, (_, i) => bridge.invoke(method('fixture.math', 'add'), [i, 1])),
    );
    equal(
      batch,
      Array.from({ length: 24 }, (_, i) => i + 1),
      '24 concurrent requests',
    );
    const second = new Connection();
    equal((await bridge.capabilities()).activeSessions, 2, 'independent sessions');
    second.close();
    let closed: BridgeError | undefined;
    try {
      await second.enumerateMethods();
    } catch (error) {
      closed = error as BridgeError;
    }
    assert(closed && closed.code === 'SESSION_CLOSED', 'closed session remained usable');
    equal((await bridge.capabilities()).activeSessions, 1, 'explicit close released native session');
    const cancelledSession = new Connection();
    const cancelled = Array.from({ length: 16 }, () =>
      cancelledSession.invoke(method('fixture.math', 'add'), [1, 2]).then(
        () => 'unexpected-success',
        (error) => error.code,
      ),
    );
    cancelledSession.close();
    equal(await Promise.all(cancelled), Array(16).fill('SESSION_CLOSED'), 'closing rejects pending requests');
    const afterCancellation = await bridge.capabilities();
    equal(afterCancellation.activeSessions, 1, 'cancelled session released');
    equal(afterCancellation.pendingRequests, 1, 'only the current capability query retains a ticket');
    return { passed: true, capabilities, methods, results, policy: Process.codeSigningPolicy };
  });
