(() => {
  const root = document.querySelector('.showcase')
  const stage = root.querySelector('.showcase-stage')
  const slides = [...stage.querySelectorAll('.showcase-slide')]
  const controls = root.querySelector('.showcase-controls')
  const choices = [...controls.querySelectorAll('[aria-controls]')]
  const film = stage.querySelector('video')
  const reduced = matchMedia('(prefers-reduced-motion: reduce)')
  let current = 0
  let timer
  let visible = true
  let hovered = matchMedia('(any-hover: hover)').matches && root.matches(':hover')
  let touch
  let outgoing

  // End each visit at a punchline in the 60 fps Spring cut.
  const breaks = [8.04, 19.16, 26.95, 35.62, 40.92, 50.8, 57.117]
  let nextBreak = breaks[0]

  function advance() {
    if (document.hidden || !visible || hovered) return
    if (stage.matches(':focus-within') || touch) {
      timer = setTimeout(advance, 1000)
      return
    }
    show(current + 1, 1)
  }

  function checkFilm() {
    if (current !== 0 || document.hidden || !visible) return
    clearTimeout(timer)
    const remaining = nextBreak - film.currentTime
    if (film.ended || remaining <= .075) {
      advance()
      return
    }
    timer = setTimeout(checkFilm, Math.max(80, remaining * 1000 - 60))
  }

  function schedule() {
    clearTimeout(timer)
    if (document.hidden || !visible) {
      film.pause()
      return
    }
    timer = setTimeout(advance, 8000)
    if (current === 0 && !film.error) {
      if (film.ended) film.currentTime = 0
      nextBreak = breaks.find(time => time > film.currentTime + 1) ?? film.duration
      if (!film.paused && film.readyState >= 3) checkFilm()
      else film.play().catch(() => {}) // A blocked autoplay still advances on the timer.
    }
  }

  function slideAcross(previous, next, direction) {
    if (outgoing) outgoing.classList.remove('departing')
    for (const slide of slides) slide.getAnimations().forEach(animation => animation.cancel())
    if (reduced.matches) return
    outgoing = previous
    previous.classList.add('departing')
    const timing = { duration: 680, easing: 'cubic-bezier(.22,.75,.16,1)' }
    const shift = offset => ({ transform: 'translateX(' + direction * offset + '%)' })
    const exit = previous.animate([shift(0), shift(-100)], timing)
    next.animate([shift(100), shift(0)], timing)
    exit.onfinish = () => previous.classList.remove('departing')
  }

  function show(index, direction) {
    const target = (index + slides.length) % slides.length
    if (target === current) return
    const previous = slides[current]
    previous.inert = true
    choices[current].removeAttribute('aria-current')
    current = target
    controls.toggleAttribute('data-dark', slides[current].hasAttribute('data-dark'))
    slides[current].inert = false
    choices[current].setAttribute('aria-current', 'true')
    slideAcross(previous, slides[current], direction)
    if (current !== 0) film.pause()
    if (current === 0 && !reduced.matches) {
      clearTimeout(timer)
      timer = setTimeout(schedule, 360)
    } else schedule()
  }

  root.addEventListener('pointerenter', event => {
    if (event.pointerType === 'mouse') hovered = true
  })
  root.addEventListener('pointerleave', event => {
    if (event.pointerType !== 'mouse' || !hovered) return
    hovered = false
    if (current === 0 && film.ended) advance()
    else schedule()
  })

  choices.forEach((choice, index) => {
    choice.addEventListener('click', () => show(index, index > current ? 1 : -1))
  })
  controls.addEventListener('keydown', event => {
    if (!['ArrowLeft','ArrowRight'].includes(event.key)) return
    event.preventDefault()
    const step = event.key === 'ArrowRight' ? 1 : -1
    show(current + step, step)
    choices[current].focus({ preventScroll: true })
  })
  stage.addEventListener('touchstart', event => {
    touch = event.touches.length === 1 ? event.touches[0] : null
  }, { passive: true })
  stage.addEventListener('touchcancel', () => { touch = null })
  stage.addEventListener('touchend', event => {
    if (!touch) return
    const end = event.changedTouches[0]
    const dx = end.clientX - touch.clientX
    const dy = end.clientY - touch.clientY
    touch = null
    if (Math.abs(dx) < Math.max(40, 1.5 * Math.abs(dy))) return
    const step = dx < 0 ? 1 : -1
    show(current + step, step)
  }, { passive: true })

  film.addEventListener('playing', checkFilm)
  film.addEventListener('ended', checkFilm)
  film.addEventListener('error', schedule)
  document.addEventListener('visibilitychange', schedule)
  new IntersectionObserver(([entry]) => {
    visible = entry.isIntersecting
    schedule()
  }).observe(stage)
  controls.hidden = false
  schedule()
})()

