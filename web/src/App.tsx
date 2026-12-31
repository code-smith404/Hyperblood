import { useState, useEffect, useRef, useCallback } from 'react'

const repo = 'https://github.com/code-smith404/Hyperblood'
const zip = `${repo}/archive/refs/heads/main.zip`
const assets = `${import.meta.env.BASE_URL}hyprblood/`

const icons = {
  drop: <><path d="M12 2.5C9 7.6 5 10.7 5 15a7 7 0 0 0 14 0c0-4.3-4-7.4-7-12.5Z"/><path d="M8.2 15.2a3.8 3.8 0 0 0 2.2 3.4"/></>,
  arrow: <><path d="M4 12h15m-6-6 6 6-6 6"/></>,
  external: <path d="M6 18 18 6M8 6h10v10"/>,
  download: <path d="M12 3v12m-4-4 4 4 4-4M5 16v5h14v-5"/>,
  layout: <><rect x="3" y="4" width="18" height="16" rx="1.5"/><path d="M13 4v16m0-8h8"/></>,
  layers: <><path d="m12 3 9 5-9 5-9-5 9-5Zm-9 9 9 5 9-5M3 16l9 5 9-5"/></>,
  code: <path d="m8 6-6 6 6 6m8-12 6 6-6 6m-2-15-4 18"/>,
  terminal: <path d="m5 6 5 6-5 6m8 0h6"/>,
  copy: <><rect x="8" y="8" width="12" height="12" rx="2"/><path d="M16 8V6a2 2 0 0 0-2-2H6a2 2 0 0 0-2 2v8a2 2 0 0 0 2 2h2"/></>,
  github: <path fill="currentColor" stroke="none" d="M12 .9a11.1 11.1 0 0 0-3.5 21.6c.55.1.76-.24.76-.53v-2.07c-3.1.67-3.75-1.32-3.75-1.32-.5-1.28-1.23-1.62-1.23-1.62-1.01-.69.08-.68.08-.68 1.12.08 1.7 1.15 1.7 1.15 1 .1 1.04 2.02 3.23 1.44.1-.73.39-1.22.71-1.5-2.47-.28-5.07-1.23-5.07-5.5 0-1.21.44-2.21 1.15-2.99-.12-.28-.5-1.41.11-2.94 0 0 .94-.3 3.05 1.14a10.62 10.62 0 0 1 5.55 0c2.12-1.44 3.05-1.14 3.05-1.14.61 1.53.23 2.66.12 2.94.71.78 1.14 1.78 1.14 2.99 0 4.28-2.6 5.22-5.08 5.49.4.35.75 1.01.75 2.04v2.57c0 .3.2.64.77.53A11.1 11.1 0 0 0 12 .9Z"/>,
  menu: <><path d="M4 6h16M4 12h16M4 18h16"/></>,
  x: <><path d="M18 6 6 18M6 6l12 12"/></>,
  chevronDown: <><path d="M6 9l6 6 6-6"/></>,
}

function Icon({ name, className = '' }: { name: keyof typeof icons; className?: string }) {
  return <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.65" strokeLinecap="round" strokeLinejoin="round" aria-hidden="true" className={`size-5 shrink-0 ${className}`}>{icons[name]}</svg>
}

const features = [
  { icon: 'layout', title: 'Master-stack tiling', text: 'One primary window on the left, everything else stacked on the right. Float, resize, or go fullscreen when tiling isn’t the right fit.' },
  { icon: 'layers', title: 'Layer shell & popups', text: 'Bars reserve space, wallpapers sit behind windows, and launchers can claim the keyboard. Menus flip, slide, or resize to fit.' },
  { icon: 'code', title: 'Policy written in Blood', text: 'Layout, focus, workspaces, and input live in .blood files. A thin C bridge passes events and sends decisions back to wlroots.' },
] as const

const shots = [
  { title: 'Master-stack', file: 'headless-3-terminals.png', alt: 'Three foot terminals tiled, with a large master on the left and two windows stacked on the right', text: 'Three foot terminals on a headless output, with a 3:2 master-stack split.' },
  { title: 'Layer shell', file: 'layers-bars.png', alt: 'Two foot terminals fitted between top and bottom bars with a small corner overlay', text: 'Top and bottom bars shrink the usable area, and the tiling adjusts automatically.' },
  { title: 'Launcher', file: 'layers-launcher.png', alt: 'A centered launcher on the overlay layer above two tiled terminals', text: 'An overlay launcher takes keyboard focus without disturbing the layout beneath it.' },
  { title: 'Popups', file: 'layers-popup.png', alt: 'A menu opening below a button in the top bar', text: 'A bar menu opens below its anchor and above the tiled windows.' },
]

const stats = [
  { label: 'Blood', value: 'Policy language', desc: 'Window management written in Blood, not C.' },
  { label: 'wlroots 0.15', value: 'Wayland backend', desc: 'Battle-tested compositor foundation.' },
  { label: '9', value: 'Workspaces', desc: 'Switch with Super + 1–9.' },
  { label: 'XWayland', value: 'X11 support', desc: 'Basic X11 application support.' },
]

const keymap = [
  ['Return', 'Open a foot terminal'],
  ['D', 'Open the wofi launcher'],
  ['Q / C', 'Close the focused window or active layer'],
  ['J / K', 'Focus the next / previous window'],
  ['Shift + J / K', 'Swap the focused window with the next / previous'],
  ['F', 'Toggle fullscreen'],
  ['V', 'Toggle floating'],
  ['1–9', 'Switch workspace'],
  ['Shift + 1–9', 'Move the focused window and follow it'],
  ['Left drag', 'Float and move a window'],
  ['Right drag', 'Resize a window'],
  ['Shift + R', 'Reload the config file'],
  ['Shift + Q / Esc', 'Quit the compositor'],
]

const clone = `git clone ${repo}.git`
const commands = `${clone}
cd Hyperblood
export BLOOD_CC=clang-16
./proto/gen.sh
blood test
blood check && blood lint
blood build
./hyprblood`

const wrap = 'mx-auto w-full max-w-[1280px] px-5 sm:px-9 lg:px-12'

function Brand() {
  return (
    <a href="#top" className="inline-flex items-center gap-2.5 rounded-xl border border-accent/30 bg-panel px-3 py-1.5 font-display text-xl font-bold tracking-[-.04em] transition-all duration-300 hover:border-accent hover:shadow-[0_0_20px_rgba(220,38,38,0.25)]">
      <span className="grid size-8 place-items-center rounded-xl border border-accent bg-accent text-[#0a0506]">
        <Icon name="drop" className="!size-[18px]" />
      </span>
      hyprblood<span className="-ml-1 text-accent">.</span>
    </a>
  )
}

function WindowLabel({ title }: { title: string }) {
  return (
    <div className="flex items-center justify-between border-b border-[#443038] bg-[#261b22] px-2 py-1.5 font-mono text-xs text-[#ded1d8] sm:px-3">
      <span className="truncate">{title}</span>
      <span aria-hidden="true" className="ml-1 flex items-center gap-1.5 text-[#bf8b98]">
        <span>−</span>
        <span>×</span>
      </span>
    </div>
  )
}

function Contours() {
  return (
    <svg
      aria-hidden="true"
      viewBox="0 0 200 105"
      preserveAspectRatio="xMidYMid slice"
      className="absolute inset-0 size-full animate-float animate-pulse-glow"
    >
      <defs>
        <radialGradient id="glow">
          <stop stopColor="#a32846" stopOpacity=".8" />
          <stop offset="1" stopColor="#1a111a" stopOpacity="0" />
        </radialGradient>
      </defs>
      <rect width="200" height="105" fill="#1b121b" />
      <ellipse cx="135" cy="65" rx="145" ry="85" fill="url(#glow)" />
      {Array.from({ length: 11 }, (_, i) => (
        <path
          key={i}
          d="M13 96C-5 65 18 23 54 18c31-5 26 33 66 25 26-5 28-42 65-39s39 49 25 77c-11 21-49 5-70 15-23 11-5 33-34 40-42 10-77-13-93-40Z"
          transform={`translate(${i * 6 - 21} ${i * 4 - 15}) rotate(${i * 4} 100 52)`}
          fill="none"
          stroke="#ff647a"
          strokeWidth=".8"
          opacity={.18 + i * .031}
        />
      ))}
    </svg>
  )
}

function Desktop() {
  const [workspace, setWorkspace] = useState(1)
  const modes = ['MASTER-STACK', 'TWO WINDOWS', 'FULLSCREEN']
  return (
    <div className="relative min-w-0 group reveal reveal-delay-3">
      <div className="pointer-events-none absolute -inset-x-4 -inset-y-8 bg-[radial-gradient(ellipse_at_55%_52%,#791e3a44,transparent_72%)] animate-pulse-glow" aria-hidden="true" />
      <div className="relative overflow-hidden rounded-2xl border border-[#5a3746]/60 bg-[#140f17]/90 backdrop-blur shadow-[0_30px_80px_rgba(0,0,0,0.8)]">
        <div className="flex min-h-10 items-center justify-between gap-2 border-b border-[#443038] bg-[#201721]/80 px-3 sm:px-4">
          <span aria-hidden="true" className="flex gap-1.5">
            <i className="size-2 rounded-full bg-[#ef4444] animate-pulse-glow" />
            <i className="size-2 rounded-full bg-[#eab308]" />
            <i className="size-2 rounded-full bg-[#22c55e]" />
          </span>
          <span className="truncate font-mono text-xs tracking-wide text-[#d6c4ce]">
            hyprblood · desktop preview
          </span>
          <Icon name="layout" className="!size-4 text-[#c89fac]" />
        </div>
        <div className="bg-[radial-gradient(ellipse_at_80%_65%,#311926,transparent_76%)] p-2.5 sm:p-3">
          <div className="mb-2.5 flex items-center justify-between gap-2 rounded border border-line bg-[#211620] px-1.5 sm:px-2">
            <div role="group" aria-label="Preview workspace" className="flex">
              {[1, 2, 3].map((n) => (
                <button
                  key={n}
                  type="button"
                  aria-label={`Workspace ${n}: ${modes[n - 1].toLowerCase()}`}
                  aria-pressed={workspace === n}
                  onClick={() => setWorkspace(n)}
                  className="grid size-10 cursor-pointer place-items-center rounded-lg font-mono text-xs text-[#d3bbc6] hover:text-accent hover:bg-accent/10 transition-all duration-200"
                >
                  <span className={`rounded-md px-2 py-1 ${workspace === n ? 'bg-accent font-bold text-[#0a0506]' : ''}`}>
                    0{n}
                  </span>
                </button>
              ))}
            </div>
            <span className="pr-1 font-mono text-xs text-[#ddadba]">
              <span className="hidden sm:inline">headless </span> / wayland
            </span>
          </div>
          <div className={`grid h-[clamp(200px,22vw,320px)] gap-2 ${workspace === 3 ? 'grid-cols-1' : 'grid-cols-[3fr_2fr]'}`}>
            <div className="min-w-0 overflow-hidden rounded-xl border border-[#ee5c78]/50 bg-[#160f17]/90 shadow-[inset_0_0_24px_#47203255]">
              <WindowLabel title="foot — main" />
              <div className="space-y-2 p-2 font-mono text-xs leading-relaxed text-[#dacbd4] sm:p-3.5">
                <p className="text-accent">~/hyprblood <span className="text-[#e5d8df]">$</span></p>
                <p><span className="text-accent">❯</span> ./hyprblood</p>
                <p className="text-[#a6dfbe]">✓ <span className="text-[#dacbd4]">Wayland ready</span></p>
                <p className="text-[#a6dfbe]">✓ <span className="text-[#dacbd4]">Headless output</span></p>
                <p className="mt-3 text-accent">❯ <span className="inline-block h-3 w-1.5 bg-accent align-middle" /></p>
              </div>
            </div>
            {workspace !== 3 && (
              <div className={`grid min-w-0 gap-2 ${workspace === 1 ? 'grid-rows-2' : 'grid-rows-1'}`}>
                <div className="overflow-hidden rounded-xl border border-[#53343f]/60 bg-[#1c121a]/90">
                  <WindowLabel title="layout.blood" />
                  <div className="space-y-1 p-2 font-mono text-xs leading-relaxed text-[#ded0d7] sm:p-3">
                    <p className="text-[#d4a4b4]">// master / stack</p>
                    <p> <span className="text-[#ff92a3]">split</span> = 3 / 5</p>
                    <p className="hidden sm:block"><span className="text-[#ff92a3]">gap</span> = 6 px</p>
                  </div>
                </div>
                {workspace === 1 && (
                  <div className="relative overflow-hidden rounded-xl border border-[#53343f]/60">
                    <Contours />
                    <span className="absolute right-2 bottom-2 rounded border border-[#844153] bg-[#251721] px-1.5 py-0.5 font-mono text-xs text-[#f0c1ce]">
                      HB / 01
                    </span>
                  </div>
                )}
              </div>
            )}
          </div>
        </div>
      </div>
      <div className="relative mt-3 flex flex-wrap items-center justify-between gap-x-3 gap-y-1 font-mono text-xs tracking-wide text-muted">
        <span className="flex items-center gap-2">
          <span className="size-1.5 rounded-full bg-[#8be4ae]" /> INTERACTIVE LAYOUT DEMO
        </span>
        <span aria-live="polite">{modes[workspace - 1]}</span>
      </div>
    </div>
  )
}

function SectionTitle({ label, title, text }: { label: string; title: string; text: string }) {
  return (
    <div className="mb-8 max-w-2xl reveal reveal-delay-1">
      <p className="eyebrow">{label}</p>
      <h2 className="mt-2.5 font-display text-4xl font-bold tracking-[-.055em] sm:text-5xl">{title}</h2>
      <p className="mt-3 text-base leading-7 text-muted">{text}</p>
    </div>
  )
}

function Gallery() {
  const [active, setActive] = useState(0)
  const [failed, setFailed] = useState<string[]>([])
  const shot = shots[active]
  return (
    <section id="screenshots" className="scroll-mt-24 border-b border-line bg-panel py-16 sm:py-20 section-accent">
      <div className={`${wrap} reveal reveal-delay-2`}>
        <SectionTitle label="02 / Screenshots" title="The desktop in action." text="Actual captures from the running compositor on a headless output." />
        <div role="group" aria-label="Choose a compositor screenshot" className="mb-8 flex flex-wrap gap-2">
          {shots.map(({ title }, i) => (
            <button
              type="button"
              key={title}
              aria-pressed={i === active}
              onClick={() => setActive(i)}
              className={`min-h-11 cursor-pointer rounded-xl border px-3.5 text-sm font-semibold transition-all duration-300 ${
                i === active
                  ? 'border-accent bg-accent/10 text-[#ffa4b1] shadow-[0_0_15px_rgba(220,38,38,0.15)]'
                  : 'border-line bg-panel text-muted hover:border-accent hover:text-accent'
              }`}
            >
              {title}
            </button>
          ))}
        </div>
        <div className="overflow-hidden rounded-2xl border border-line bg-panel shadow-deep">
          {failed.includes(shot.file) ? (
            <div className="grid aspect-video place-items-center px-6 text-center text-muted">
              This capture couldn’t load.
              <a href={`${repo}/tree/main/artifacts`} className="text-accent underline">
                View the originals on GitHub
              </a>
            </div>
          ) : (
            <img
              key={shot.file}
              src={`${assets}${shot.file}`}
              alt={shot.alt}
              width="1280"
              height="720"
              loading="lazy"
              onError={() => setFailed((files) => [...files, shot.file])}
              className="aspect-video w-full object-cover"
            />
          )}
          <figcaption aria-live="polite" className="border-t border-line px-4 py-3.5 text-sm text-muted">
            {shot.text}
          </figcaption>
        </div>
      </div>
    </section>
  )
}

function Stat({ label, value, desc }: { label: string; value: string; desc: string }) {
  return (
    <div className="reveal reveal-delay-2 card-interactive p-6">
      <div className="flex items-center gap-2 mb-3">
        <span className="font-display text-2xl font-bold text-accent">{value}</span>
        <span className="text-muted text-sm">{label}</span>
      </div>
      <p className="text-xs font-mono text-muted tracking-wide">{desc}</p>
    </div>
  )
}

function FeatureCard({ icon, title, text }: { icon: keyof typeof icons; title: string; text: string }) {
  return (
    <article className="card-interactive reveal reveal-delay-2">
      <span className="grid size-11 place-items-center rounded-xl border border-[#663041] bg-[#2f1823]/80 text-accent mb-4">
        <Icon name={icon} className="!size-5" />
      </span>
      <h3 className="mt-2 font-display text-xl font-bold tracking-tight">{title}</h3>
      <p className="mt-3 text-[15px] leading-6 text-muted">{text}</p>
    </article>
  )
}

function Nav() {
  const [open, setOpen] = useState(false)
  return (
    <header className="nav-glass">
      <div className={`${wrap} flex min-h-[70px] flex-wrap items-center justify-between gap-x-4`}>
        <Brand />
        <div className="order-3 flex w-full flex-wrap items-center justify-between gap-x-3 text-sm font-medium text-muted sm:order-none sm:w-auto sm:justify-center md:gap-7">
          {[
            ['Features', '#features'],
            ['Screenshots', '#screenshots'],
            ['Keybindings', '#keybindings'],
            ['Build', '#build'],
          ].map(([name, href]) => (
            <a
              href={href}
              key={href}
              className="inline-flex min-h-11 items-center rounded-xl px-3 py-1.5 transition-colors duration-200 hover:text-accent hover:bg-accent/5"
            >
              {name}
            </a>
          ))}
        </div>
        <div className="flex items-center gap-2">
          <button
            onClick={copy}
            type="button"
            className="btn-ghost hidden sm:inline-flex"
            title="Copy build commands"
          >
            <Icon name="copy" className="!size-4" /> <span>Copy commands</span>
          </button>
          <a href={repo} className="btn-secondary hidden sm:inline-flex">
            <Icon name="github" className="!size-4" /> GitHub <Icon name="external" className="!size-3.5 text-muted" />
          </a>
          <button
            onClick={() => setOpen(!open)}
            type="button"
            className="rounded-xl p-2 text-muted transition-colors hover:text-accent hover:bg-panel md:hidden"
            aria-label="Open menu"
            aria-expanded={open}
          >
            {open ? <Icon name="x" className="!size-5" /> : <Icon name="menu" className="!size-5" />}
          </button>
        </div>
      </div>
      <nav className={`mobile-nav ${open ? 'open' : ''}`}>
        <div className="flex items-center justify-between px-6 py-4 border-b border-line">
          <Brand />
          <button onClick={() => setOpen(false)} type="button" className="text-muted hover:text-accent">
            <Icon name="x" className="!size-5" />
          </button>
        </div>
        <div className="flex-1 px-6 py-6 space-y-1">
          {[
            ['Features', '#features'],
            ['Screenshots', '#screenshots'],
            ['Keybindings', '#keybindings'],
            ['Build', '#build'],
            ['GitHub', repo],
          ].map(([name, href]) => (
            <a
              key={href}
              href={href}
              onClick={() => setOpen(false)}
              className="block px-4 py-3 rounded-xl text-sm font-medium text-muted transition-colors hover:text-accent hover:bg-panel/50"
            >
              {name}
            </a>
          ))}
        </div>
        <div className="px-6 py-6">
          <button onClick={copy} type="button" className="w-full btn-ghost">
            <Icon name="copy" className="!size-4" /> Copy build commands
          </button>
        </div>
      </nav>
    </header>
  )
}

export default function App() {
  const [copyStatus, setCopyStatus] = useState('')
  const revealRefs = useRef<IntersectionObserver | null>(null)

  async function copy() {
    try {
      await navigator.clipboard.writeText(commands)
      setCopyStatus('Copied')
      setTimeout(() => setCopyStatus(''), 2000)
    } catch {
      setCopyStatus('Select the commands to copy them manually.')
    }
  }

  useEffect(() => {
    const observer = new IntersectionObserver(
      (entries) => {
        entries.forEach((entry) => {
          if (entry.isIntersecting) {
            entry.target.classList.add('active')
            observer.unobserve(entry.target)
          }
        })
      },
      { threshold: 0.1 }
    )
    document.querySelectorAll('.reveal').forEach((el) => observer.observe(el))
    revealRefs.current = observer
    return () => observer.disconnect()
  }, [])

  return (
    <div id="top" className="min-h-screen bg-canvas text-ink selection:bg-accent selection:text-ink">
      <a href="#main" className="sr-only z-50 rounded bg-accent px-4 py-3 text-[#0a0506] focus:not-sr-only focus:absolute focus:top-2 focus:left-2">
        Skip to content
      </a>
      <Nav />
      <main id="main">
        {/* Hero */}
        <section aria-labelledby="hero-title" className="relative isolate overflow-hidden border-b border-line section-accent">
          <div aria-hidden="true" className="pointer-events-none absolute inset-0 -z-10 bg-[radial-gradient(ellipse_at_80%_36%,#311625_0%,transparent_57%)]" />
          <div aria-hidden="true" className="pointer-events-none absolute inset-0 -z-10 bg-[linear-gradient(to_right,#80536524_1px,transparent_1px),linear-gradient(to_bottom,#80536524_1px,transparent_1px)] bg-size-[36px_36px] [mask-image:linear-gradient(105deg,transparent_24%,#000_100%)]" />
          <div className={`${wrap} grid items-center gap-10 pt-12 pb-10 sm:pt-17 sm:pb-13 lg:grid-cols-[.88fr_1.12fr] lg:gap-9 lg:pt-20 lg:pb-17`}>
            <div className="relative reveal reveal-delay-1">
              <p className="eyebrow inline-flex items-center gap-2 rounded-full border border-accent/30 bg-accent/10 px-3 py-1.5 !text-xs text-accent">
                <span className="size-1.5 rounded-full bg-accent" /> WAYLAND COMPOSITOR
              </p>
              <h1 id="hero-title" className="mt-6 font-display text-[clamp(2.9rem,6.6vw,5rem)] leading-[.98] font-bold tracking-[-.076em] lg:text-[clamp(3.7rem,5.55vw,5rem)]">
                Tiled by design.<br />
                <span className="text-accent">Built in Blood.</span>
              </h1>
              <p className="mt-6 max-w-[445px] text-[17px] leading-[1.65] text-muted">
                Hyprblood is a Hyprland-inspired Wayland compositor. Blood decides how your windows behave; wlroots
                handles the plumbing.
              </p>
              <div className="mt-7 flex flex-wrap gap-3">
                <a href={zip} className="btn-primary">
                  <Icon name="download" className="!size-[18px]" /> Download source
                </a>
                <a href={`${repo}#readme`} className="btn-secondary">
                  <Icon name="github" className="!size-[18px]" /> Read the docs
                  <Icon name="external" className="!size-3.5 text-muted" />
                </a>
              </div>
              <p className="mt-4 font-mono text-sm text-muted">
                Linux <span className="px-1 text-accent">/</span> Source build
              </p>
            </div>
            <Desktop />
          </div>
        </section>

        {/* Stats */}
        <div className="border-b border-line bg-panel/50">
          <div className={`${wrap} grid grid-cols-2 divide-line md:grid-cols-4 md:divide-x`}>
            {stats.map((stat, i) => (
              <Stat key={stat.label} {...stat} className={i === 0 ? 'reveal reveal-delay-2' : i === 1 ? 'reveal reveal-delay-3' : i === 2 ? 'reveal reveal-delay-4' : 'reveal reveal-delay-5'} />
            ))}
          </div>
        </div>

        {/* Features */}
        <section id="features" className={`${wrap} scroll-mt-24 py-14 sm:py-[72px]`}>
          <SectionTitle label="01 / Core features" title="Window management, in Blood." text="The compositor keeps desktop policy separate from the low-level display code." />
          <div className="grid gap-4 md:grid-cols-3">
            {features.map((feature) => (
              <FeatureCard key={feature.title} {...feature} />
            ))}
          </div>
          <div className="mt-6 rounded-2xl border border-line bg-panel p-6 sm:p-8 reveal reveal-delay-3">
            <h3 className="font-display text-xl font-bold">How the two halves talk</h3>
            <ol className="mt-4 grid gap-3 sm:grid-cols-3">
              {[
                ['01', 'wlroots receives an event'],
                ['02', 'Blood decides what to do'],
                ['03', 'The C bridge applies it'],
              ].map(([n, text]) => (
                <li key={n} className="flex items-center gap-2.5 rounded-xl border border-line bg-canvas px-3 py-3 text-sm">
                  <span className="font-mono text-accent">{n}</span>
                  {text}
                </li>
              ))}
            </ol>
            <p className="mt-4 text-sm leading-6 text-muted">
              Basic X11 windows can tile through XWayland. Some X11 menus and launchers don’t follow the same focus
              and workspace rules as native Wayland surfaces.
            </p>
          </div>
        </section>

        <Gallery />

        {/* Keybindings */}
        <section id="keybindings" className={`${wrap} scroll-mt-24 py-16 sm:py-20`}>
          <SectionTitle label="03 / Keybindings" title="Start with Super." text="Super is the logo key. Hold it with any of the keys or pointer gestures below." />
          <dl className="grid overflow-hidden rounded-2xl border border-line bg-panel">
            {keymap.map(([key, action]) => (
              <div key={key} className="kb-row">
                <dt>
                  <kbd className="kbd">{key}</kbd>
                </dt>
                <dd className="text-sm text-muted">{action}</dd>
              </div>
            ))}
          </dl>
        </section>

        {/* Build / Install */}
        <section id="build" className="scroll-mt-24 border-y border-line bg-[#0a0a0a] py-16 sm:py-20 section-accent">
          <div className={`${wrap} grid gap-8 lg:grid-cols-[.8fr_1.2fr]`}>
            <div className="reveal reveal-delay-3">
              <SectionTitle label="04 / Build from source" title="Build Hyprblood on Linux." text="There’s no prebuilt binary. Start with the source and get the Blood toolchain on your PATH." />
              <p className="mb-6 max-w-[420px] text-sm leading-6 text-muted">
                The upstream build uses clang-16 and wlroots 0.15. See the README for the Debian/Ubuntu dependency
                list and headless launch instructions.
              </p>
              <div className="flex flex-wrap gap-3">
                <a href={zip} className="btn-primary">
                  <Icon name="download" /> Source ZIP
                </a>
                <a href={`${repo}#build-and-run`} className="btn-secondary">
                  Build requirements <Icon name="external" className="!size-4" />
                </a>
              </div>
            </div>
            <div className="min-w-0 overflow-hidden rounded-2xl border border-line bg-canvas shadow-deep">
              <div className="flex items-center justify-between gap-3 border-b border-line bg-panel px-4 sm:px-6 py-3">
                <span className="font-mono text-sm text-muted">build.sh</span>
                <button onClick={copy} type="button" className="inline-flex min-h-10 cursor-pointer items-center gap-2 rounded-lg px-2 text-xs font-semibold text-accent hover:text-[#0a0506] hover:bg-accent/10 transition-colors">
                  <Icon name="copy" className="!size-4" /> {copyStatus === 'Copied' ? 'Copied' : 'Copy commands'}
                </button>
              </div>
              <div className="terminal-block">
                <div className="terminal-header">
                  <div className="terminal-dots">
                    <span className="terminal-dot terminal-dot-red" aria-label="close" />
                    <span className="terminal-dot terminal-dot-yellow" aria-label="minimize" />
                    <span className="terminal-dot terminal-dot-green" aria-label="maximize" />
                  </div>
                  <span className="text-xs font-mono text-muted">bash — 80 × 24</span>
                </div>
                <pre className="terminal-body whitespace-pre-wrap [overflow-wrap:anywhere] p-4 sm:p-5 text-ink">
                  <code>{commands}</code>
                </pre>
              </div>
              <p role="status" className={copyStatus && copyStatus !== 'Copied' ? 'px-4 pb-4 text-sm text-muted' : 'sr-only'}>
                {copyStatus}
              </p>
            </div>
          </div>
        </section>
      </main>

      <footer className={`${wrap} flex flex-wrap items-center justify-between gap-x-5 gap-y-2 py-10 border-t border-line`}>
        <Brand />
        <div className="flex items-center gap-4 text-sm text-muted font-mono">
          <p>A Wayland compositor by code-smith404</p>
          <a href={repo} className="inline-flex items-center gap-2 rounded-xl text-sm font-semibold text-accent hover:text-accent-hover transition-colors">
            Project on GitHub <Icon name="external" className="!size-4" />
          </a>
        </div>
      </footer>
    </div>
  )
}
