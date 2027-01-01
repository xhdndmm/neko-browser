    const style::StyleEngine& styles;
    const graphics::FontRegistry* registry; // may be null (monospace fallback)
    const ImageProvider* images;            // may be null (no decoded images)
    // The initial containing block (the viewport), which position: fixed
    // boxes anchor to (CSS 2.2 §10.1).
    float viewport_width = 0;
    float viewport_height = 0;

    // Decoded backgrounds belong to the element regardless of the formatting
    // context. Reattach them on every layout, including after resize.
    std::unique_ptr<LayoutBox> CreateElementBox(dom::Element& element) const
    {
      auto box = std::make_unique<LayoutBox>();
      box->element = &element;
      box->style = styles.StyleFor(element);
      if (box->style.background_image) {
        box->background_image_url = *box->style.background_image;
        if (images != nullptr && !IsReplacedElement(element.tag_name())) {
          box->background_image = images->Find(element);
        }
      }
      return box;
    }

    // Records on |box| which form control it is and its `checked` / `disabled`
    // state.  BuildFormControl does this for the controls whose geometry it
    // derives itself; the generic builders call it because <button> reaches them
    // instead (the UA sheet makes it an inline-block).
