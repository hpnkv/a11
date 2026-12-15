import createModule from './build/threaded/a11_wasm_native_test.mjs';

const module = await createModule({noInitialRun: true, preRun: [module => {
  for (const name of ['A11_POOL_THREADS', 'A11_FIBER_WATCHDOG',
    'A11_FIBER_WATCHDOG_ABORT']) {
    if (process.env[name] !== undefined) module.ENV[name] = process.env[name];
  }
}]});
await module.callMain(process.argv.slice(2));
process.exitCode = module._a11_wasm_native_test_status();
