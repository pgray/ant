var print = console.log.bind(console);

globalThis.$262 = {
  global: globalThis,
  AbstractModuleSource: Object.getPrototypeOf(WebAssembly.Module),

  gc() {
    if (typeof globalThis.gc === "function") return globalThis.gc();
    throw new ReferenceError("gc() not available");
  },

  createRealm() {
    var prelude = $SOURCE;
    var vm = process.getBuiltinModule("node:vm");
    var ctx = vm.createContext({ console, process });
    vm.runInContext(prelude, ctx);
    ctx.$262.context = ctx;
    return ctx.$262;
  },

  evalScript(code) {
    var vm = process.getBuiltinModule("node:vm");
    return this.context ? vm.runInContext(code, this.context) : vm.runInThisContext(code);
  },

  detachArrayBuffer(buffer) {
    if (!buffer.detached) buffer.transfer();
    return null;
  },
};

// Agents are workers. They are set up on first use, so other tests pay nothing.
Object.defineProperty($262, "agent", {
  configurable: true,
  enumerable: true,

  get() {
    var { Worker, MessageChannel, receiveMessageOnPort } = process.getBuiltinModule("node:worker_threads");
    var never = new Int32Array(new SharedArrayBuffer(4));
    var received = new Int32Array(new SharedArrayBuffer(4));
    var reports = [];
    var workers = [];

    var setup = `
      var { parentPort, workerData } = process.getBuiltinModule("node:worker_threads");
      var { reports, received, never } = workerData;
      globalThis.$262 = {
        agent: {
          receiveBroadcast(callback) {
            parentPort.once("message", ({ buffer, id }) => {
              Atomics.add(received, 0, 1);
              Atomics.notify(received, 0);
              callback(buffer, id);
            });
          },
          report(value) { reports.postMessage(String(value)); },
          sleep(ms) { Atomics.wait(never, 0, 0, ms); },
          monotonicNow() { return performance.now(); },
          leaving() {},
        },
      };
    `;

    var agent = {
      start(source) {
        var { port1, port2 } = new MessageChannel();
        var worker = new Worker(`{${setup}}\n(0, eval)(${JSON.stringify(source)});`, {
          eval: true,
          workerData: { reports: port2, received, never },
          transferList: [port2],
        });
        worker.on("error", (error) => { throw error; });
        worker.unref();
        workers.push(worker);
        reports.push(port1);
      },

      // returns once every agent has the buffer
      broadcast(buffer, id) {
        var expected = Atomics.load(received, 0) + workers.length;
        for (var worker of workers) worker.postMessage({ buffer, id });
        for (var count; (count = Atomics.load(received, 0)) < expected; ) Atomics.wait(received, 0, count);
      },

      getReport() {
        for (var port of reports) {
          var report = receiveMessageOnPort(port);
          if (report) return report.message;
        }
        return null;
      },

      sleep(ms) { Atomics.wait(never, 0, 0, ms); },
      monotonicNow() { return performance.now(); },
    };

    Object.defineProperty(this, "agent", { value: agent, writable: true });
    return agent;
  },
});
