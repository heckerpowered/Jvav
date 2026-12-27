(() => {
  const example = document.querySelector(".bit-example");
  const bits = [...example.querySelectorAll("button")];
  const result = example.querySelector("output");

  for (const bit of bits) {
    bit.disabled = false;
    bit.addEventListener("click", () => {
      const enabled = bit.getAttribute("aria-pressed") !== "true";
      bit.setAttribute("aria-pressed", String(enabled));
      bit.textContent = enabled ? "1" : "0";
      result.value = parseInt(bits.map(button => button.textContent).join(""), 2);
    });
  }
  example.querySelector("small").hidden = false;
})();
