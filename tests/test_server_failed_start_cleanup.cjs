const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const net = require('node:net');

// Have glibc overwrite freed memory, so that touching a freed server crashes.
if (!process.env.MALLOC_PERTURB_) {
  const { status, signal } = spawnSync(process.execPath, [__filename], {
    env: { ...process.env, MALLOC_PERTURB_: '165' },
    stdio: 'inherit',
  });
  assert.strictEqual(signal, null);
  process.exit(status);
}

const holder = net.createServer();
holder.listen(0, '127.0.0.1', async () => {
  const { port } = holder.address();

  for (let attempt = 0; attempt < 4; attempt++) {
    assert.throws(
      () => Ant.serve({ hostname: '127.0.0.1', port, fetch: () => new Response('no') }),
      { code: 'EADDRINUSE' }
    );
    assert.throws(() => Ant.serve({ fd: 1 << 20, fetch: () => new Response('no') }), { code: 'EINVAL' });
    await new Promise(resolve => setTimeout(resolve, 5));
  }

  holder.close(() => {
    const server = Ant.serve({ hostname: '127.0.0.1', port, fetch: () => new Response('yes') });
    fetch(`http://127.0.0.1:${port}/`).then(response => response.text()).then(async text => {
      assert.strictEqual(text, 'yes');
      await server.stop(true);
      console.log('ok');
    });
  });
});
