# Apply a project-owned, exact no-intersection fast path to a build-tree copy.
# The checked-in third-party source remains the reference and is never written.
function(inlong_prepare_clipper_scanbeam source output result)
    file(READ "${source}" engine)
    string(REPLACE "\r\n" "\n" engine "${engine}")
    string(SHA256 engine_sha "${engine}")
    # Reviewed Clipper2 2.0.1 engine with the existing Orca node allocator.
    if(NOT engine_sha STREQUAL "3122c49b4d85b717e2ac970d181c7b5d64a71fe348a2c4af400ca2c1a676a5a1")
        set(${result} FALSE PARENT_SCOPE)
        return()
    endif()
    get_filename_component(source_absolute "${source}" REALPATH)
    get_filename_component(output_absolute "${output}" REALPATH)
    if(source_absolute STREQUAL output_absolute OR IS_SYMLINK "${output}")
        message(FATAL_ERROR "Clipper fast path must not overwrite its reference source")
    endif()

    set(anchor "    AdjustCurrXAndCopyToSEL(top_y);\n")
    string(FIND "${engine}" "${anchor}" position)
    if(position LESS 0)
        message(FATAL_ERROR "Reviewed Clipper scanbeam anchor is missing")
    endif()
    set(fast_path [=[
    // Project in AEL order and collect edges that end on this scanline.
    // SEL links are scratch here and are rebuilt if any edges cross.
    Active* first_ending = nullptr;
    Active** ending_tail = &first_ending;
    bool has_maximum = false;
    const auto project = [&](Active& edge) -> int64_t
    {
      if (edge.top.y != top_y) return TopX(edge, top_y);
      if (!has_maximum)
      {
        *ending_tail = &edge;
        if (IsMaxima(edge))
          has_maximum = true;
        else
          ending_tail = &edge.jump;
      }
      return edge.top.x;
    };
    Active* first_unordered = actives_->next_in_ael;
    int64_t previous_x = actives_->curr_x = project(*actives_);
    while (first_unordered)
    {
      const int64_t x = first_unordered->curr_x = project(*first_unordered);
      if (x < previous_x)
        break;
      previous_x = x;
      first_unordered = first_unordered->next_in_ael;
    }
    if (!first_unordered)
    {
      if (!has_maximum) *ending_tail = nullptr;
      // A non-ending head represents an ordered beam with no endpoints.
      sel_ = first_ending ? first_ending : actives_;
      if (first_ending)
        first_ending->prev_in_sel = has_maximum ? nullptr : first_ending;
      return false;
    }

    // The ordered prefix may have only one out-of-order adjacent pair.
    // Prove that swapping this pair orders the whole beam before skipping the
    // merge. The stable merge would create the exact same single intersection.
    Active* left_of_crossing = first_unordered->prev_in_ael;
    Active* first_unprojected = first_unordered->next_in_ael;
    if (!left_of_crossing->prev_in_ael ||
        left_of_crossing->prev_in_ael->curr_x <= first_unordered->curr_x)
    {
      int64_t previous = left_of_crossing->curr_x;
      while (first_unprojected)
      {
        const int64_t x = first_unprojected->curr_x = TopX(*first_unprojected, top_y);
        first_unprojected = first_unprojected->next_in_ael;
        if (x < previous)
        {
          // A final-edge inversion also needs the stable merge.
          left_of_crossing = nullptr;
          break;
        }
        previous = x;
      }
      if (left_of_crossing && !first_unprojected)
      {
        AddNewIntersectNode(*left_of_crossing, *first_unordered, top_y);
        return true;
      }
    }

    // Restore ordinary SEL links and reuse every projection already made.
    sel_ = actives_;
    const auto copy_links = [](Active* edge)
    {
      edge->prev_in_sel = edge->prev_in_ael;
      edge->next_in_sel = edge->next_in_ael;
      edge->jump = edge->next_in_sel;
    };
    for (Active* edge = sel_; edge != first_unprojected; edge = edge->next_in_ael)
      copy_links(edge);
    for (Active* edge = first_unprojected; edge; edge = edge->next_in_ael)
    {
      copy_links(edge);
      edge->curr_x = TopX(*edge, top_y);
    }

]=])
    string(REPLACE "${anchor}" "${fast_path}" optimized "${engine}")

    # DoIntersections and DoTopOfScanbeam are consecutive in this engine.
    # SEL is scratch at this boundary and is reset before horizontal use.
    set(intersections_anchor [=[
  void ClipperBase::DoIntersections(const int64_t top_y)
  {
    if (BuildIntersectList(top_y))
    {
      ProcessIntersectList();
      intersect_nodes_.clear();
    }
  }
]=])
    set(intersections_patch [=[
  void ClipperBase::DoIntersections(const int64_t top_y)
  {
    sel_ = nullptr;
    if (BuildIntersectList(top_y))
    {
      ProcessIntersectList();
      intersect_nodes_.clear();
      // Intersection processing writes intersection X into curr_x.
      sel_ = nullptr;
    }
  }
]=])
    set(top_anchor [=[
    sel_ = nullptr;  // sel_ is reused to flag horizontals (see PushHorz below)
    Active* e = actives_;
]=])
    set(top_patch [=[
    Active* first_ending = sel_;
    const bool projected = first_ending != nullptr;
    sel_ = nullptr;  // sel_ is reused to flag horizontals (see PushHorz below)
    if (projected)
    {
      if (first_ending->top.y != y) return;
      if (first_ending->prev_in_sel == first_ending)
      {
        // Intermediate edges stay in AEL order. PushHorz only uses next_in_sel,
        // so it cannot interfere with the endpoint links stored in jump.
        for (Active* edge = first_ending; edge;)
        {
          Active* next = edge->jump;
          if (IsHotEdge(*edge)) AddOutPt(*edge, edge->top);
          if (edge->outside_outrec) AddOutsidePoint(*edge, edge->top);
          UpdateEdgeIntoAEL(edge);
          if (IsHorizontal(*edge)) PushHorz(*edge);
          edge = next;
        }
        return;
      }
    }
    // Maxima can remove and reorder active edges. Preserve the original
    // traversal from the first endpoint on those beams.
    Active* e = projected ? first_ending : actives_;
]=])
    set(project_again [=[
      else // i.e. not the top of the edge
        e->curr_x = TopX(*e, y);
]=])
    set(restore_projection [=[
      else if (!projected)
        e->curr_x = TopX(*e, y);
]=])
    foreach(fragment IN ITEMS intersections_anchor top_anchor project_again)
        string(FIND "${optimized}" "${${fragment}}" fragment_position)
        if(fragment_position LESS 0)
            message(FATAL_ERROR "Reviewed Clipper projection anchor is missing: ${fragment}")
        endif()
    endforeach()
    string(REPLACE "${intersections_anchor}" "${intersections_patch}" optimized "${optimized}")
    string(REPLACE "${top_anchor}" "${top_patch}" optimized "${optimized}")
    string(REPLACE "${project_again}" "${restore_projection}" optimized "${optimized}")

    # Upstream Clipper2 #1115: local minima are already sorted by descending
    # Y, so merge them with the dynamic scanline queue instead of pushing all
    # minima into the priority queue during Reset().
    set(local_minima_anchor [=[
    LocalMinimaList::const_reverse_iterator i;
    for (i = minima_list_.rbegin(); i != minima_list_.rend(); ++i)
      InsertScanline((*i)->vertex->pt.y);

    current_locmin_iter_ = minima_list_.begin();
]=])
    set(local_minima_patch [=[
    // Inlong: local minima are already sorted by descending Y. Merge them
    // with the dynamic scanline queue in PopScanline instead of pushing all
    // minima up front.
    current_locmin_iter_ = minima_list_.begin();
]=])
    string(FIND "${optimized}" "${local_minima_anchor}" local_minima_position)
    if(local_minima_position LESS 0)
        message(FATAL_ERROR "Reviewed Clipper local-minima anchor is missing")
    endif()
    string(REPLACE "${local_minima_anchor}" "${local_minima_patch}" optimized "${optimized}")

    set(pop_scanline_anchor [=[
  bool ClipperBase::PopScanline(int64_t& y)
  {
    if (scanline_list_.empty()) return false;
    y = scanline_list_.top();
    scanline_list_.pop();
    while (!scanline_list_.empty() && y == scanline_list_.top())
      scanline_list_.pop();  // Pop duplicates.
    return true;
  }
]=])
    set(pop_scanline_patch [=[
  bool ClipperBase::PopScanline(int64_t& y)
  {
    // The local minima list is sorted by descending Y. Merge its next value
    // with the dynamic scanline queue without changing the emitted order.
    bool has_locmin = current_locmin_iter_ != minima_list_.end();
    if (scanline_list_.empty())
    {
      if (!has_locmin) return false;
      y = (*current_locmin_iter_)->vertex->pt.y;
      return true;
    }
    y = scanline_list_.top();
    // Keep the queue top when a higher local minimum is emitted; it belongs
    // to the next scanbeam and must be compared again on the next call.
    if (has_locmin && (*current_locmin_iter_)->vertex->pt.y > y)
      y = (*current_locmin_iter_)->vertex->pt.y;
    while (!scanline_list_.empty() && y == scanline_list_.top())
      scanline_list_.pop(); // Pop duplicates.
    return true;
  }
]=])
    string(FIND "${optimized}" "${pop_scanline_anchor}" pop_scanline_position)
    if(pop_scanline_position LESS 0)
        message(FATAL_ERROR "Reviewed Clipper PopScanline anchor is missing")
    endif()
    string(REPLACE "${pop_scanline_anchor}" "${pop_scanline_patch}" optimized "${optimized}")

    get_filename_component(output_directory "${output}" DIRECTORY)
    file(MAKE_DIRECTORY "${output_directory}")
    set(existing "")
    if(EXISTS "${output}")
        file(READ "${output}" existing)
    endif()
    if(NOT existing STREQUAL optimized)
        file(WRITE "${output}" "${optimized}")
    endif()
    set(${result} TRUE PARENT_SCOPE)
endfunction()

function(inlong_enable_clipper_scanbeam_fast_path target)
    get_target_property(source_directory ${target} SOURCE_DIR)
    set(original "${source_directory}/Clipper2Lib/src/clipper.engine.cpp")
    set(generated "${CMAKE_BINARY_DIR}/generated/inlong_clipper/clipper.engine.cpp")
    inlong_prepare_clipper_scanbeam("${original}" "${generated}" prepared)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${original}")
    if(NOT prepared)
        message(STATUS "Clipper scanbeam fast path inactive: engine revision needs review")
        return()
    endif()

    get_target_property(original_sources ${target} SOURCES)
    set(optimized_sources)
    foreach(source IN LISTS original_sources)
        get_filename_component(absolute "${source}" ABSOLUTE BASE_DIR "${source_directory}")
        if(absolute STREQUAL original)
            list(APPEND optimized_sources "${generated}")
        else()
            list(APPEND optimized_sources "${absolute}")
        endif()
    endforeach()
    set_property(TARGET ${target} PROPERTY SOURCES "${optimized_sources}")
    message(STATUS "Clipper scanbeam fast path enabled for the reviewed engine")
endfunction()
