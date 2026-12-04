export function findExport(module: Module, name: string) {
  if (typeof module.findExportByName === 'function') return module.findExportByName(name);
  try {
    const address = module.getExportByName(name);
    return address || null;
  } catch (_) {
    return null;
  }
}

export function bindNativeApi(module: Module) {
  const bind = <A extends NativeFunctionArgumentType[]>(
    name: string,
    result: 'uint32' | 'int32',
    args: [...A],
  ) => new NativeFunction(module.getExportByName(`frida_arkts_bridge_${name}`), result, args);
  const bindOptional = <A extends NativeFunctionArgumentType[]>(
    name: string,
    result: 'uint32' | 'int32',
    args: [...A],
  ) => {
    const address = findExport(module, `frida_arkts_bridge_${name}`);
    return address !== null ? new NativeFunction(address, result, args) : null;
  };
  return {
    open: bind('open', 'uint32', []),
    submit: bind('submit', 'uint32', ['uint32', 'pointer']),
    read: bind('read', 'int32', ['uint32', 'uint32', 'pointer', 'uint32']),
    release: bind('release', 'uint32', ['uint32', 'uint32']),
    close: bind('close', 'uint32', ['uint32']),
    pendingCallbacks: bindOptional('pending_callbacks', 'uint32', ['uint32']),
    releaseObject: bindOptional('release_object', 'uint32', ['uint32', 'uint32']),
  };
}
